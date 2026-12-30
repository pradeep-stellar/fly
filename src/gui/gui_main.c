#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE 1 /* dirent d_type */
#define _DEFAULT_SOURCE 1

#include "fly/allow.h"
#include "fly/docs.h"
#include "fly/registry.h"
#include "fly/runtime.h"
#include "fly/store.h"

#include "../core/checkpoint.h"
#include "../core/hot_reload.h"
#include "../core/rebuild.h"
#include "../core/repomap.h"
#include "../core/worktree.h"
#include "gui_blocks.h"
#include "gui_clay.h"
#include "gui_docx.h"
#include "gui_export.h"
#include "gui_git.h"
#include "gui_gpu.h"
#include "gui_icon.h"
#include "gui_img.h"
#include "gui_internal.h"
#include "gui_links.h"
#ifdef __APPLE__
#include "gui_macos_menu.h"
#endif
#include "gui_md.h"
#include "gui_svg.h"
#include "gui_syntax.h"
#include "gui_text.h"
#include "gui_tour.h"
#include "gui_usage.h"
#include "gui_viz.h"
#include "gui_widgets.h"

#include <ctype.h>
#include <SDL3/SDL.h>
#include <hb-ot.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#include <dirent.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* ------------------------------------------------------------------------- */
/* Built-in visual demo tags (Clay CUSTOM commands).                         */
/* ------------------------------------------------------------------------- */



static fly_viz_tag_t g_ui_icon_tags[4096];
static int           g_ui_icon_tag_count = 0;

static float         g_mouse_x = -1000.0f;
static float         g_mouse_y = -1000.0f;
fly_viz_tag_t g_blk_viz_tags[64];
size_t        g_blk_viz_tag_count = 0;

const char *k_kannada_sample    = "ಕನ್ನಡ — ಸ್ವಾಗತ! ಸಂಯುಕ್ತಾಕ್ಷರಗಳು: ಕ್ಷ, ಜ್ಞ, ಸ್ತ್ರೀ, ಪ್ರಸಾದ್, ಒತ್ತಕ್ಷರ";
const char *k_devanagari_sample = "देवनागरी — नमस्ते! संयुक्ताक्षर: क्ष, ज्ञ, श्री, प्रणाम, हिन्दी व्याकरण";
static const char *k_tamil_sample      = "தமிழ் — வணக்கம்! ஸ்ரீ, க்ஷ, தமிழ் எழுத்துக்கள்";
static const char *k_telugu_sample     = "తెలుగు — స్వాగతం! క్ష, జ్ఞ, శ్రీ, ప్రసాద్";
static const char *k_malayalam_sample  = "മലയാളം — സ്വാഗതം! ക്ഷ, ജ്ഞ, ശ്രീ";
static const char *k_bengali_sample    = "বাংলা — স্বাগতম! ক্ষ, জ্ঞ, শ্রী";
static const char *k_gujarati_sample   = "ગુજરાતી — સ્વાગત છે! ક્ષ, જ્ઞ, શ્રી";
static const char *k_gurmukhi_sample   = "ਪੰਜਾਬੀ — ਸਤਿ ਸ੍ਰੀ ਅਕਾਲ!";
static const char *k_odia_sample       = "ଓଡ଼ିଆ — ସ୍ୱାଗତ! କ୍ଷ, ଜ୍ଞ, ଶ୍ରୀ";

const char *k_sample_diff =
    "@@ -38,6 +38,12 @@ static fly_tls_ctx_t *rt_ensure_tls(void *ctx)\n"
    " static fly_tls_ctx_t *rt_ensure_tls(void *ctx) {\n"
    "-    /* eager CA parse during init: 178 ms on ftlc */\n"
    "-    rt->tls_ctx = fly_tls_ctx_create_with_ca();\n"
    "+    if (rt->tls_ctx != nullptr) return rt->tls_ctx;\n"
    "+    /* lazy init on first https:// request: 4.39 ms cold boot */\n"
    "+    fly_tls_ctx_t *tctx = nullptr;\n"
    "+    if (fly_tls_ctx_create(&tctx) == FLY_OK) {\n"
    "+        size_t certs = 0;\n"
    "+        (void)fly_tls_load_system_ca(tctx, &certs);\n"
    "+        rt->tls_ctx = tctx;\n"
    "+    }\n"
    "     return rt->tls_ctx;\n"
    " }";

/* ------------------------------------------------------------------------- */
/* Per-frame string arena (guarantees zero dangling Clay_String slices).     */
/* ------------------------------------------------------------------------- */



/* ------------------------------------------------------------------------- */
/* Thread-safe event queue from agent worker thread -> SDL main thread.      */

static void ui_ev_queue_init(ui_ev_queue_t *q, uint32_t sdl_ev_type) {
    memset(q, 0, sizeof(*q));
    pthread_mutex_init(&q->mu, nullptr);
    q->sdl_ev_type = sdl_ev_type;
}

static void ui_ev_queue_destroy(ui_ev_queue_t *q) {
    pthread_mutex_lock(&q->mu);
    for (size_t i = 0; i < q->count; i++) free(q->items[i].text);
    free(q->items);
    q->items = nullptr;
    q->count = 0;
    q->cap = 0;
    pthread_mutex_unlock(&q->mu);
    pthread_mutex_destroy(&q->mu);
}

static void ui_ev_push_id_sid(ui_ev_queue_t *q, ui_ev_kind_t kind, const char *name, const char *id, const char *sid, const char *text, bool is_error) {
    pthread_mutex_lock(&q->mu);
    if (q->count == q->cap) {
        size_t ncap = (q->cap == 0) ? 64 : q->cap * 2;
        ui_ev_t *ni = (ui_ev_t *)realloc(q->items, ncap * sizeof(ui_ev_t));
        if (ni) { q->items = ni; q->cap = ncap; }
    }
    if (q->count < q->cap) {
        ui_ev_t *e = &q->items[q->count++];
        memset(e, 0, sizeof(*e));
        e->kind = kind;
        e->is_error = is_error;
        if (name) snprintf(e->name, sizeof(e->name), "%s", name);
        if (id) snprintf(e->id, sizeof(e->id), "%s", id);
        if (sid) snprintf(e->sid, sizeof(e->sid), "%s", sid);
        if (text) e->text = strdup(text);
    }
    pthread_mutex_unlock(&q->mu);

    SDL_Event sev;
    memset(&sev, 0, sizeof(sev));
    sev.type = q->sdl_ev_type;
    SDL_PushEvent(&sev);
}

static void ui_ev_push_id(ui_ev_queue_t *q, ui_ev_kind_t kind, const char *name, const char *id, const char *text, bool is_error) {
    ui_ev_push_id_sid(q, kind, name, id, nullptr, text, is_error);
}

static void ui_ev_push(ui_ev_queue_t *q, ui_ev_kind_t kind, const char *name, const char *text, bool is_error) {
    ui_ev_push_id(q, kind, name, nullptr, text, is_error);
}


static void clear_pending_imgs(gui_app_t *app) {
    for (size_t i = 0; i < 4; i++) {
        free(app->pending_img_b64[i]);
        app->pending_img_b64[i] = nullptr;
        app->pending_img_names[i][0] = '\0';
        app->pending_img_mimes[i][0] = '\0';
    }
    app->pending_img_count = 0;
}

static void remove_pending_img(gui_app_t *app, size_t idx) {
    if (idx >= app->pending_img_count) return;
    free(app->pending_img_b64[idx]);
    for (size_t i = idx; i + 1 < app->pending_img_count; i++) {
        app->pending_img_b64[i] = app->pending_img_b64[i + 1];
        snprintf(app->pending_img_names[i], sizeof(app->pending_img_names[i]), "%s", app->pending_img_names[i + 1]);
        snprintf(app->pending_img_mimes[i], sizeof(app->pending_img_mimes[i]), "%s", app->pending_img_mimes[i + 1]);
    }
    app->pending_img_count--;
    app->pending_img_b64[app->pending_img_count] = nullptr;
}

static void queue_pending_image(gui_app_t *app, const char *name, const char *mime, const uint8_t *raw, size_t raw_len) {
    if (!app || !raw || raw_len == 0 || raw_len > 8u * 1024u * 1024u || app->pending_img_count >= 4) return;
    char *b64 = nullptr;
    if (fly_base64_encode(raw, raw_len, &b64, nullptr) != FLY_OK || !b64) return;
    size_t idx = app->pending_img_count++;
    snprintf(app->pending_img_names[idx], sizeof(app->pending_img_names[idx]), "%s", name && name[0] ? name : "image.png");
    snprintf(app->pending_img_mimes[idx], sizeof(app->pending_img_mimes[idx]), "%s", mime && mime[0] ? mime : "image/png");
    app->pending_img_b64[idx] = b64;
}

static const char *theme_mode_name(int m) {
    if (m == 1) return "dark";
    if (m == 2) return "light";
    return "system";
}

static int parse_theme_mode(const char *s) {
    if (!s || !s[0]) return 0;
    if (strcmp(s, "dark") == 0) return 1;
    if (strcmp(s, "light") == 0) return 2;
    return 0;
}

static const char *style_vibe_name(int vibe) {
    return (vibe == 1) ? "warm" : "crisp";
}

static int parse_style_vibe(const char *s) {
    if (!s || !s[0]) return 0;
    if (strcmp(s, "warm") == 0 || strcmp(s, "editorial") == 0) return 1;
    return 0;
}

static void invalidate_svg_textures(gui_app_t *app) {
    for (size_t i = 0; i < app->blocks.count; i++) {
        fly_ui_block_t *b = &app->blocks.items[i];
        if (b->kind == FLY_BLK_SVG && b->viz_data) {
            fly_gpu_destroy_image(&app->gpu, (SDL_GPUTexture *)b->viz_data);
            b->viz_data = nullptr;
            b->svg_failed = false;
        }
    }
}

static void resolve_theme(gui_app_t *app) {
    bool prev = app->theme_is_light;
    if (app->theme_mode == 1) app->theme_is_light = false;
    else if (app->theme_mode == 2) app->theme_is_light = true;
    else app->theme_is_light = (SDL_GetSystemTheme() == SDL_SYSTEM_THEME_LIGHT);
    if (prev != app->theme_is_light) {
        invalidate_svg_textures(app);
    }
}

static void caret_reset(gui_app_t *app) {
    app->caret_visible = true;
    app->caret_last_ms = SDL_GetTicks();
}

/* Newest at the end; using a text again moves it there. */
static void history_push(history_vec_t *h, const char *s, const char *dir, int uses) {
    if (!s || s[0] == '\0') return;
    history_item_t it = { .text = strdup(s), .dir = strdup(dir), .uses = uses, .ts_ms = fly_now_ms(), .ok = -1 };
    size_t at = h->count;
    while (at > 0 && strcmp(h->items[at - 1].text, s) != 0) at--;
    if (at > 0 && it.text && it.dir) {
        history_item_t *old = &h->items[at - 1];
        it.uses += old->uses;
        free(old->text);
        free(old->dir);
        memmove(old, old + 1, (h->count - at) * sizeof(*old));
        h->count--;
    } else if (h->count == h->cap) {
        size_t ncap = (h->cap == 0) ? 16 : h->cap * 2;
        history_item_t *ni = realloc(h->items, ncap * sizeof(*ni));
        if (ni) {
            h->items = ni;
            h->cap = ncap;
        }
    }
    if (!it.text || !it.dir || h->count == h->cap) {
        free(it.text);
        free(it.dir);
        return;
    }
    h->items[h->count++] = it;
    h->cursor = (int)h->count;
}

/* Returns the row id, or 0 when the line was not saved. */
static int64_t history_save(const gui_app_t *app, const char *s) {
    int64_t id = 0;
    if (!app->window || !app->rt->store || !fly_toml_get_bool(&app->rt->config, "history.save", true)) return 0; /* self-tests have no window */
    const char *kind = s[0] == '!' ? "shell" : s[0] == '/' ? "slash" : "prompt";
    if (fly_store_history_add(app->rt->store, fly_now_ms(), app->rt->session.id, app->rt->cwd, kind, s, &id) != FLY_OK) {
        FLY_LOGI("history", "line not saved");
        return 0;
    }
    return id;
}

static void history_unescape(char *s) {
    char *w = s;
    for (; *s; s++) {
        if (*s == '\\' && s[1]) *w++ = *++s == 'n' ? '\n' : *s;
        else *w++ = *s;
    }
    *w = '\0';
}

/* Move the old ~/.fly/history text file into the database, then delete it: it was never filtered. */
static void history_import_file(fly_store_t *store, const char *db_path) {
    const char *home = getenv("HOME");
    if (!store || !home || !home[0]) return;
    char path[1080];
    snprintf(path, sizeof(path), "%s/.fly/fly.db", home);
    if (strcmp(path, db_path) != 0) return; /* never move it into a --db file */
    snprintf(path, sizeof(path), "%s/.fly/history", home);
    FILE *fp = fopen(path, "rb");
    if (!fp) return;
    char *line = nullptr;
    size_t cap = 0;
    ssize_t n;
    bool ok = true;
    while (ok && (n = getline(&line, &cap, fp)) > 0) {
        if (line[n - 1] == '\n') line[n - 1] = '\0';
        history_unescape(line);
        if (!line[0]) continue;
        const char *kind = line[0] == '!' ? "shell" : line[0] == '/' ? "slash" : "prompt";
        ok = fly_store_history_add(store, 0, nullptr, "", kind, line, nullptr) == FLY_OK;
    }
    ok = ok && !ferror(fp);
    free(line);
    fclose(fp);
    if (ok) (void)unlink(path);
}

static void history_free(history_vec_t *h);

static void history_load(history_vec_t *h, fly_store_t *store, const char *db_path) {
    history_import_file(store, db_path);
    fly_history_record_t *rows = nullptr;
    size_t n = 0;
    if (!store || fly_store_history_list(store, 20000, &rows, &n) != FLY_OK) return;
    history_item_t *items = n > 0 ? malloc(n * sizeof(*items)) : nullptr;
    if (items) {
        history_free(h);
        h->items = items;
        h->cap = n;
        for (size_t i = 0; i < n; i++) {
            if (!rows[i].text || !rows[i].cwd) continue;
            h->items[h->count++] = (history_item_t){ .text = rows[i].text, .dir = rows[i].cwd, .uses = (int)rows[i].uses, .ts_ms = rows[i].ts_ms, .ok = rows[i].ok };
            rows[i].text = rows[i].cwd = nullptr; /* moved, not copied */
        }
        h->cursor = (int)h->count;
    }
    fly_history_record_array_free(rows, n);
}

/* A typed path as a shell would read it: ~ is home, and anything relative starts in the workspace. */
static void typed_path(const gui_app_t *app, const char *in, char *out, size_t cap) {
    const char *home = getenv("HOME");
    if (in[0] == '~' && (in[1] == '/' || in[1] == '\0') && home && home[0]) snprintf(out, cap, "%s%s", home, in + 1);
    else if (in[0] == '/') snprintf(out, cap, "%s", in);
    else snprintf(out, cap, "%s/%s", strcmp(app->rt->cwd, "/") == 0 ? "" : app->rt->cwd, in);
}

/* The shell history file to offer for import: $HISTFILE, then zsh, then bash. */
static bool shell_history_path(char *out, size_t cap) {
    const char *home = getenv("HOME"), *hf = getenv("HISTFILE");
    if (hf && hf[0] && snprintf(out, cap, "%s", hf) < (int)cap && access(out, R_OK) == 0) return true;
    static const char *const names[] = { ".zsh_history", ".bash_history" };
    for (int i = 0; home && home[0] && i < 2; i++) {
        if (snprintf(out, cap, "%s/%s", home, names[i]) < (int)cap && access(out, R_OK) == 0) return true;
    }
    return false;
}

/* Has its own database connection: a transaction on the shared one would mix with other threads' writes. */
static void *history_worker_main(void *arg) {
    gui_app_t *app = (gui_app_t *)arg;
    const char *path = app->history_import_path;
    char msg[640];
    fly_store_t *store = nullptr;
    bool ok = fly_store_open(app->rt->db_path, &store) == FLY_OK;
    if (path[0]) {
        size_t n = 0;
        fly_status_t st = ok ? fly_store_history_import(store, path, &n) : FLY_ERR_IO;
        ok = st == FLY_OK;
        const char *base = strrchr(path, '/');
        if (ok) snprintf(msg, sizeof(msg), "Imported %zu commands, recognized secrets removed. Type ! to use them", n);
        else snprintf(msg, sizeof(msg), st == FLY_ERR_NOT_FOUND ? "Can't read %.100s" : "Nothing imported from %.100s", base ? base + 1 : path);
    } else {
        fly_history_replay_t r = {};
        ok = ok && fly_store_history_replay(store, 500, &r) == FLY_OK;
        if (!ok) snprintf(msg, sizeof(msg), "Couldn't read the history.");
        else if (r.commands == 0) snprintf(msg, sizeof(msg), "No shell commands saved yet. Run one with `!`, or use `/history import`.");
        else snprintf(msg, sizeof(msg),
                      "Replayed your last %zu commands, guessing each one only from what came before it.\n\n"
                      "| Typed | Guess shown | Guess right |\n| --- | --- | --- |\n"
                      "| nothing | %zu of %zu | %zu (%zu%%) |\n| first 3 letters | %zu of %zu | %zu (%zu%%) |\n",
                      r.commands, r.next_shown, r.commands, r.next_right, r.next_right * 100 / r.commands,
                      r.typed_shown, r.typed, r.typed_right, r.typed ? r.typed_right * 100 / r.typed : 0);
    }
    fly_store_close(store);
    ui_ev_push(&app->evq, UI_EV_HISTORY_JOB_DONE, path[0] ? "import" : "test", msg, !ok);
    return nullptr;
}

/* `import_path` nullptr = /history test. */
static void history_job_start(gui_app_t *app, const char *import_path) {
    if (app->history_worker_active) {
        snprintf(app->status_msg, sizeof(app->status_msg), "Still working on the history");
        return;
    }
    snprintf(app->history_import_path, sizeof(app->history_import_path), "%s", import_path ? import_path : "");
    app->history_worker_active = pthread_create(&app->history_worker, nullptr, history_worker_main, app) == 0;
    snprintf(app->status_msg, sizeof(app->status_msg), "%s", !app->history_worker_active ? "Couldn't start the history job"
             : import_path ? "Importing shell history" : "Testing suggestions");
}

static void history_free(history_vec_t *h) {
    for (size_t i = 0; i < h->count; i++) {
        free(h->items[i].text);
        free(h->items[i].dir);
    }
    free(h->items);
    memset(h, 0, sizeof(*h));
}

/* ------------------------------------------------------------------------- */
/* Custom GPU visualization renderer (chart + Bezier node-edge diagram).     */
/* ------------------------------------------------------------------------- */

void draw_custom_viz(fly_gpu_t *gpu, fly_text_engine_t *te,
                            Clay_BoundingBox bb, void *custom_data) {
    fly_viz_tag_t *tag = (fly_viz_tag_t *)custom_data;
    if (!tag) return;

    if (tag->kind == VIZ_BLOCK_CHART && tag->ptr) {
        fly_viz_draw_chart(gpu, te, bb, (fly_viz_chart_t *)tag->ptr, g_mouse_x, g_mouse_y);
        return;
    }
    if (tag->kind == VIZ_BLOCK_GRAPH && tag->ptr) {
        fly_viz_draw_graph(gpu, te, bb, (fly_viz_graph_t *)tag->ptr, g_mouse_x, g_mouse_y);
        return;
    }
    if (tag->kind == VIZ_BLOB_IMAGE && tag->ptr) {
        SDL_GPUTexture *tex = (SDL_GPUTexture *)tag->ptr;
        fly_gpu_push_image(gpu, tex, bb.x, bb.y, bb.width, bb.height, (fly_rgba_t){ 1, 1, 1, 1 });
        return;
    }
    if (tag->kind == VIZ_UI_ICON && tag->ptr) {
        SDL_GPUTexture *tex = (SDL_GPUTexture *)tag->ptr;
        fly_gpu_push_image(gpu, tex, bb.x, bb.y, bb.width, bb.height, tag->tint);
        return;
    }
    if (tag->kind == VIZ_WIDGET_SPARK && tag->ptr) {
        const fly_widget_node_t *wn = (const fly_widget_node_t *)tag->ptr;
        if (wn->vals && wn->val_count >= 2) {
            fly_chart_series_t s = {
                .color = { 0.44f, 0.86f, 0.66f, 1.0f },
                .ys = wn->vals,
                .count = wn->val_count,
            };
            fly_viz_chart_t tmp = { .kind = FLY_CHART_SPARKLINE, .series = &s, .series_count = 1 };
            fly_viz_draw_chart(gpu, te, bb, &tmp, g_mouse_x, g_mouse_y);
        }
        return;
    }

    if (tag->kind == VIZ_PERF_CHART) {
        static const float vals[] = { 0.14f, 0.28f, 0.24f, 0.46f, 0.58f, 0.52f, 0.78f, 0.91f, 0.86f, 0.96f };
        int n = (int)(sizeof(vals) / sizeof(vals[0]));
        float pad_x = 16.0f, pad_y = 20.0f;
        float gx = bb.x + pad_x, gy = bb.y + pad_y;
        float gw = bb.width - pad_x * 2.0f, gh = bb.height - pad_y * 2.0f - 6.0f;
        if (gw < 20.0f || gh < 20.0f) return;

        fly_rgba_t grid_c = { 0.24f, 0.27f, 0.34f, 0.45f };
        for (int i = 0; i <= 4; i++) {
            float y = gy + gh * ((float)i / 4.0f);
            fly_gpu_push_line_aa(gpu, gx, y, gx + gw, y, 1.0f, grid_c);
        }

        fly_rgba_t fill_top = { 0.32f, 0.65f, 1.0f, 0.28f };
        fly_rgba_t fill_bot = { 0.32f, 0.65f, 1.0f, 0.02f };
        fly_rgba_t line_c   = { 0.42f, 0.76f, 1.0f, 1.0f };

        for (int i = 0; i < n - 1; i++) {
            float x0 = gx + gw * ((float)i / (float)(n - 1));
            float x1 = gx + gw * ((float)(i + 1) / (float)(n - 1));
            float y0 = gy + gh * (1.0f - vals[i]);
            float y1 = gy + gh * (1.0f - vals[i + 1]);
            float yb = gy + gh;
            fly_gpu_push_tri(gpu, x0, y0, x1, y1, x1, yb, fill_top, fill_top, fill_bot);
            fly_gpu_push_tri(gpu, x0, y0, x1, yb, x0, yb, fill_top, fill_bot, fill_bot);
            fly_gpu_push_line_aa(gpu, x0, y0, x1, y1, 2.5f, line_c);
        }
        for (int i = 0; i < n; i++) {
            float px = gx + gw * ((float)i / (float)(n - 1));
            float py = gy + gh * (1.0f - vals[i]);
            fly_gpu_push_box(gpu, px - 4.0f, py - 4.0f, 8.0f, 8.0f, 4, 4, 4, 4,
                             (fly_rgba_t){ 0.85f, 0.94f, 1.0f, 1.0f }, line_c, 1.5f, 1.5f, 1.5f, 1.5f);
        }
        const char *lbl = "vector_aa  |  ftlc JSON parse: 469 MB/s  |  RPC cold boot: 4.39 ms";
        const fly_shaped_line_t *sl = fly_text_shape(te, lbl, strlen(lbl), FLY_FONT_MONO, 11);
        fly_gpu_push_text(gpu, te, sl, gx, bb.y + 1.0f, (fly_rgba_t){ 0.65f, 0.72f, 0.82f, 1.0f });
    } else if (tag->kind == VIZ_FLOW_GRAPH) {
        float cy = bb.y + bb.height * 0.5f;
        float nw = 106.0f, nh = 34.0f;
        float x0 = bb.x + 14.0f;
        float x1 = bb.x + bb.width * 0.5f - nw * 0.5f;
        float x2 = bb.x + bb.width - nw - 14.0f;

        fly_rgba_t edge = { 0.45f, 0.84f, 0.66f, 0.9f };
        fly_gpu_push_bezier_aa(gpu, x0 + nw, cy, x0 + nw + 26, cy - 22, x1 - 26, cy + 22, x1, cy, 2.2f, edge, 20);
        fly_gpu_push_bezier_aa(gpu, x1 + nw, cy, x1 + nw + 26, cy - 22, x2 - 26, cy + 22, x2, cy, 2.2f, edge, 20);

        struct { float x; const char *t; fly_rgba_t b; } nodes[3] = {
            { x0, "HarfBuzz",   { 0.38f, 0.68f, 1.0f, 1.0f } },
            { x1, "Clay v0.14", { 0.45f, 0.84f, 0.66f, 1.0f } },
            { x2, "SDL_GPU",    { 0.95f, 0.64f, 0.36f, 1.0f } },
        };
        for (int i = 0; i < 3; i++) {
            fly_gpu_push_box(gpu, nodes[i].x, cy - nh * 0.5f, nw, nh, 8, 8, 8, 8,
                             (fly_rgba_t){ 0.13f, 0.15f, 0.20f, 1.0f }, nodes[i].b, 1.5f, 1.5f, 1.5f, 1.5f);
            const fly_shaped_line_t *nl = fly_text_shape(te, nodes[i].t, strlen(nodes[i].t), FLY_FONT_MONO, 12);
            fly_gpu_push_text(gpu, te, nl,
                              nodes[i].x + (nw - nl->width) * 0.5f,
                              cy - nl->line_height * 0.5f,
                              (fly_rgba_t){ 0.90f, 0.93f, 0.98f, 1.0f });
        }
    }
}

/* ------------------------------------------------------------------------- */
/* Self-test (headless Indic/HarfBuzz/FreeType/Clay verification).           */
/* ------------------------------------------------------------------------- */

/* Forward-declared editing helpers (defined below build_ui). */
static size_t line_start_pos(const char *buf, size_t pos);
static size_t line_end_pos(const char *buf, size_t len, size_t pos);
static size_t utf8_prev_word(const char *buf, size_t len, size_t pos);
static size_t utf8_next_word(const char *buf, size_t len, size_t pos);


int collect_slash_items(const fly_runtime_t *rt, const char *query, slash_item_t *out, int max_items);
static bool str_contains_ci(const char *hay, const char *needle);
int find_at_mention_start(const char *buf, size_t caret, char *out_query, size_t qcap);
static void input_sel_clear(gui_app_t *app);

static bool persist_skip_managed_key(const char *k);

static fly_status_t selftest_dummy_cmd(const char *args, void *ctx, fly_buf_t *out) {
    (void)args; (void)ctx; (void)out; return FLY_OK;
}

static bool selftest_hot_reload_owners(void) {
    fly_host_ext_state_t *st = fly_host_ext_create();
    if (!st) return false;
    fly_api_t api;
    fly_host_ext_bind_api(&api, st);
    fly_command_def_t c1 = { .name = "keep_me", .description = "a", .handler = selftest_dummy_cmd };
    fly_command_def_t c2 = { .name = "drop_me", .description = "b", .handler = selftest_dummy_cmd };
    fly_host_ext_set_owner(st, "mod_a");
    bool ok1 = (api.register_command(&api, &c1) == FLY_OK);
    fly_host_ext_set_owner(st, "mod_b");
    bool ok2 = (api.register_command(&api, &c2) == FLY_OK);
    fly_host_ext_set_owner(st, nullptr);
    fly_host_ext_unregister_owner(st, "mod_b");
    bool ok = ok1 && ok2 &&
              fly_host_command_count(st) == 1 &&
              fly_host_find_command(st, "keep_me") != nullptr &&
              fly_host_find_command(st, "drop_me") == nullptr &&
              fly_hot_reload_supported();
    fly_host_ext_destroy(st);
    return ok;
}

static bool selftest_allow(void);
static bool selftest_trust(void);
static bool selftest_theme(void);
static bool selftest_flow(void);
static bool selftest_workspaces(void);
static bool selftest_xray(void);
static bool selftest_window(void);

int fly_gui_self_test(void) {
    printf("[GUI G1] Self-test: HarfBuzz + FreeType + Clay v0.14 + Cluster Wrap\n");
    fly_text_engine_t te;
    if (!fly_text_init(&te, 2.0f)) {
        fprintf(stderr, "[GUI G1] fly_text_init failed\n");
        return 1;
    }

    printf("Loaded %u font faces:\n", te.fonts.face_count);
    for (uint32_t i = 0; i < te.fonts.face_count; i++) {
        printf("  [%u] %s\n", i, te.fonts.faces[i].path);
    }

    struct { const char *label; const char *text; uint16_t font; } cases[] = {
        { "english",    "fly GUI G1 — Clay + SDL_GPU + HarfBuzz + FreeType", FLY_FONT_UI },
        { "mono",       "fn shape(buf: &str) -> Vec<Glyph> // +42 -7",       FLY_FONT_MONO },
        { "kannada",    k_kannada_sample,    FLY_FONT_UI },
        { "devanagari", k_devanagari_sample, FLY_FONT_UI },
        { "tamil",      k_tamil_sample,      FLY_FONT_UI },
        { "telugu",     k_telugu_sample,     FLY_FONT_UI },
        { "malayalam",  k_malayalam_sample,  FLY_FONT_UI },
        { "bengali",    k_bengali_sample,    FLY_FONT_UI },
        { "gujarati",   k_gujarati_sample,   FLY_FONT_UI },
        { "gurmukhi",   k_gurmukhi_sample,   FLY_FONT_UI },
        { "odia",       k_odia_sample,       FLY_FONT_UI },
        { "mixed",      "Query: ಕನ್ನಡ + देवनागरी + SELECT * FROM entries;",  FLY_FONT_UI },
        { "symbols",    "✓ ✗ → ⇒ ≤ ≠ ∞ ★ ☐ ☑ ⌘ ⏎ ● ▶ └── █ 中文 日本語",      FLY_FONT_UI },
        { "emoji",      "🔧 Fix ✅ 🧪 ⚠️ 1️⃣ 👩‍💻 👍🏽 🇮🇳 ಕನ್ನಡ 🚀 done",         FLY_FONT_UI_BOLD },
    };

    int failed = 0;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        size_t len = strlen(cases[i].text);
        const fly_shaped_line_t *sl = fly_text_shape(&te, cases[i].text, len, cases[i].font, 16);
        uint32_t rastered = 0;
        bool missing = false;
        for (size_t g = 0; g < sl->glyph_count; g++) {
            if (sl->glyphs[g].glyph_id == 0) missing = true;
            if (fly_text_get_glyph(&te, sl->glyphs[g].face_idx, sl->glyphs[g].glyph_id, sl->glyphs[g].px_size)) rastered++;
        }
        size_t mid_byte = fly_text_hit_test(sl, cases[i].text, len, sl->width * 0.5f);
        float caret = fly_text_caret_x(sl, mid_byte);

        fly_wrapped_line_t *wlines = nullptr;
        size_t wcount = 0;
        fly_text_wrap(&te, cases[i].text, len, cases[i].font, 16, 180.0f, &wlines, &wcount);
        free(wlines);

        printf("  %-11s glyphs=%3zu  raster=%3u  w=%6.1f  lh=%4.1f  wrap=%zu  mid=%zu@%.1f  %s\n",
               cases[i].label, sl->glyph_count, rastered, sl->width, sl->line_height,
               wcount, mid_byte, caret, missing ? "MISSING_GLYPH" : "ok");
        if (sl->glyph_count == 0 || sl->width <= 0.0f || missing || wcount == 0) failed++;
    }

    /* Emoji: pictures in the font, joined sequences are one glyph, neighbours keep the text font. */
    if (te.fonts.emoji_face >= 0) {
        const char *em = "1 👩‍💻 ok";
        const fly_shaped_line_t *el = fly_text_shape(&te, em, strlen(em), FLY_FONT_UI, 16);
        float plain_h = fly_text_shape(&te, "ok", 2, FLY_FONT_UI, 16)->line_height;
        size_t pictures = 0;
        for (size_t g = 0; g < el->glyph_count; g++) {
            if (el->glyphs[g].face_idx != te.fonts.emoji_face) continue;
            hb_blob_t *png = hb_ot_color_glyph_reference_png(te.fonts.faces[te.fonts.emoji_face].hb_font, el->glyphs[g].glyph_id);
            if (hb_blob_get_length(png) > 0) pictures++;
            hb_blob_destroy(png);
        }
        size_t end = 2 + strlen("👩‍💻");
        bool em_ok = pictures == 1 && el->line_height == plain_h && el->glyphs[0].face_idx == te.fonts.ui_face &&
                     el->glyphs[el->glyph_count - 1].face_idx == te.fonts.ui_face &&
                     fly_utf8_next_cluster(em, strlen(em), 2) == end && fly_utf8_prev_cluster(em, strlen(em), end) == 2;
        printf("  emoji       color picture, ZWJ joined, line height kept %s\n", em_ok ? "ok" : "FAILED");
        if (!em_ok) failed++;
    }

    /* Verify Indic grapheme cluster stepping keeps Kannada conjunct ಕ್ಷ intact. */
    const char *ksha = "ಕ್ಷ"; /* क + virama + ष style: KA + VIRAMA + SSA */
    size_t klen = strlen(ksha);
    size_t next_c = fly_utf8_next_cluster(ksha, klen, 0);
    size_t prev_c = fly_utf8_prev_cluster(ksha, klen, klen);
    printf("  cluster     kannada 'ಕ್ಷ' bytes=%zu next(0)=%zu prev(end)=%zu %s\n",
           klen, next_c, prev_c, (next_c == klen && prev_c == 0) ? "ok" : "SPLIT_ERROR");
    if (next_c != klen || prev_c != 0) failed++;

    bool viz_ok = fly_viz_self_test();
    printf("  viz         DAG layout + cycle safety + table sort %s\n", viz_ok ? "ok" : "FAILED");
    if (!viz_ok) failed++;

    bool wid_ok = fly_widget_self_test();
    printf("  widget      JSON AST + slider/toggle + action JSON %s\n", wid_ok ? "ok" : "FAILED");
    if (!wid_ok) failed++;

    bool syn_ok = fly_syntax_self_test();
    printf("  syntax      tokenizer + split diff pairing %s\n", syn_ok ? "ok" : "FAILED");
    if (!syn_ok) failed++;

    bool svg_ok = fly_svg_self_test();
    printf("  svg         NanoSVG parse + RGBA rasterize %s\n", svg_ok ? "ok" : "FAILED");
    if (!svg_ok) failed++;

    bool img_ok = fly_img_self_test();
    printf("  image       stb_image BMP/PNG decode + ext %s\n", img_ok ? "ok" : "FAILED");
    if (!img_ok) failed++;

    bool md_ok = fly_md_self_test();
    printf("  markdown    headings/tasks/tables/inline spans %s\n", md_ok ? "ok" : "FAILED");
    if (!md_ok) failed++;

    bool lnk_ok = fly_links_self_test();
    printf("  links       URL + filepath scan & resolve %s\n", lnk_ok ? "ok" : "FAILED");
    if (!lnk_ok) failed++;

    bool exp_ok = fly_export_self_test();
    printf("  export      markdown + html + json parse %s\n", exp_ok ? "ok" : "FAILED");
    if (!exp_ok) failed++;

    bool docx_ok = fly_docx_self_test();
    printf("  docx        miniz zip + OOXML + Indic UTF-8 %s\n", docx_ok ? "ok" : "FAILED");
    if (!docx_ok) failed++;

    /* Layout regression check: tall scrollable stream must NEVER push ComposerRow off-screen. */
    fly_clay_ctx_t lclay;
    bool pin_ok = false;
    if (fly_clay_init(&lclay, &te, 1280.0f, 760.0f, draw_custom_viz)) {
        float body_h = 760.0f - 50.0f;
        float comp_h = 46.0f;
        float stream_h = body_h - 28.0f - 12.0f - comp_h;
        Clay_BeginLayout();
        CLAY({ .id = CLAY_ID("T_Root"), .layout = { .layoutDirection = CLAY_TOP_TO_BOTTOM, .sizing = { CLAY_SIZING_FIXED(1280), CLAY_SIZING_FIXED(760) } } }) {
            CLAY({ .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(50) } } }) {}
            CLAY({ .layout = { .layoutDirection = CLAY_TOP_TO_BOTTOM, .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(body_h) }, .padding = { 18, 18, 14, 14 }, .childGap = 12 }, .clip = { .vertical = true } }) {
                CLAY({ .id = CLAY_ID("T_Stream"), .layout = { .layoutDirection = CLAY_TOP_TO_BOTTOM, .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(stream_h) } }, .clip = { .vertical = true } }) {
                    for (int i = 0; i < 40; i++) CLAY({ .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(80) } } }) {}
                }
                CLAY({ .id = CLAY_ID("T_Comp"), .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(comp_h) } } }) {}
            }
        }
        (void)Clay_EndLayout();
        Clay_ElementData cd = Clay_GetElementData(CLAY_ID("T_Comp"));
        pin_ok = cd.found && (cd.boundingBox.y + cd.boundingBox.height <= 760.5f) && (cd.boundingBox.y >= 650.0f);
        fly_clay_destroy(&lclay);
    }
    printf("  layout      pinned ComposerRow under 3200px overflow %s\n", pin_ok ? "ok" : "FAILED");
    if (!pin_ok) failed++;

    const char *ml = "hello world\nfoo bar baz";
    size_t mllen = strlen(ml);
    bool ed_ok = (line_start_pos(ml, 16) == 12) &&
                 (line_end_pos(ml, mllen, 2) == 11) &&
                 (line_end_pos(ml, mllen, 16) == mllen) &&
                 (utf8_prev_word(ml, mllen, 19) == 16) &&
                 (utf8_next_word(ml, mllen, 12) == 15) &&
                 (utf8_prev_word("ಕ್ಷ test", strlen("ಕ್ಷ test"), strlen("ಕ್ಷ test")) == strlen("ಕ್ಷ "));
    printf("  editing     line start/end + word jump + Indic %s\n", ed_ok ? "ok" : "FAILED");
    if (!ed_ok) failed++;

    slash_item_t si[FLY_SLASH_MAX];
    int sn_all = collect_slash_items(nullptr, "/", si, FLY_SLASH_MAX);
    int sn_exp = collect_slash_items(nullptr, "/exp", si, FLY_SLASH_MAX);
    int sn_none = collect_slash_items(nullptr, "hello", si, FLY_SLASH_MAX);
    bool slash_ok = (sn_all >= 20) && (sn_exp == 5) && (sn_none == 0);
    printf("  slash       menu filter (all=%d exp=%d plain=%d) %s\n", sn_all, sn_exp, sn_none, slash_ok ? "ok" : "FAILED");
    if (!slash_ok) failed++;

    fly_store_t *fstore = nullptr;
    bool fav_ok = false;
    if (fly_store_open(":memory:", &fstore) == FLY_OK && fstore) {
        int64_t id1 = 0, id2 = 0, fid = 0;
        bool a1 = (fly_store_fav_add(fstore, "s1", "First", "assistant", "Assistant", "first snippet", "first full", &id1) == FLY_OK);
        bool a2 = (fly_store_fav_add(fstore, "s2", "Second", "code", "c", "second snippet", "int x = 1;", &id2) == FLY_OK);
        fly_favorite_record_t *list = nullptr;
        size_t lcnt = 0;
        bool l_ok = (fly_store_fav_list(fstore, 10, &list, &lcnt) == FLY_OK && lcnt == 2 && list[0].id == id2 && list[1].id == id1);
        bool f_ok = (fly_store_fav_find(fstore, "s1", "first full", &fid) == FLY_OK && fid == id1);
        bool r_ok = (fly_store_fav_remove(fstore, id2) == FLY_OK);
        fly_favorite_record_array_free(list, lcnt);
        list = nullptr; lcnt = 0;
        bool l2_ok = (fly_store_fav_list(fstore, 10, &list, &lcnt) == FLY_OK && lcnt == 1 && list[0].id == id1);
        fly_favorite_record_array_free(list, lcnt);
        fly_store_close(fstore);
        fav_ok = a1 && a2 && l_ok && f_ok && r_ok && l2_ok;
    }
    printf("  favorites   SQLite add/rev-chrono/find/remove %s\n", fav_ok ? "ok" : "FAILED");
    if (!fav_ok) failed++;

    bool eco_ok = false;
    {
        fly_store_t *estore = nullptr;
        bool p_ok = false, m_ok = false, g_ok = false;
        if (fly_store_open(":memory:", &estore) == FLY_OK && estore) {
            fly_session_record_t es = {};
            if (fly_store_session_create(estore, "/tmp", "eco-s1", nullptr, &es) == FLY_OK) {
                fly_plan_item_t items[2] = {
                    { .title = "Wire LSP", .status = "done", .position = 0 },
                    { .title = "Run tests", .status = "in_progress", .position = 1 },
                };
                fly_plan_item_t *plist = nullptr;
                size_t pcnt = 0;
                p_ok = (fly_store_plan_replace(estore, es.id, items, 2) == FLY_OK) &&
                       (fly_store_plan_list(estore, es.id, &plist, &pcnt) == FLY_OK && pcnt == 2 && strcmp(plist[0].title, "Wire LSP") == 0);
                free(plist);
                p_ok = p_ok && (fly_store_plan_clear(estore, es.id) == FLY_OK);
            }
            fly_memory_record_t *mlist = nullptr;
            size_t mcnt = 0;
            m_ok = (fly_store_memory_set(estore, "global", "build_cmd", "FLY_CC=ftlc make build-only") == FLY_OK) &&
                   (fly_store_memory_search(estore, "ftlc", 5, &mlist, &mcnt) == FLY_OK && mcnt == 1 && strcmp(mlist[0].key, "build_cmd") == 0);
            fly_memory_record_array_free(mlist, mcnt);
            /* Hardened FTS5 search: hyphens, colons, reserved keywords, punctuation must not error. */
            m_ok = m_ok && (fly_store_memory_set(estore, "global", "model_hint", "prefer claude-sonnet foo:bar") == FLY_OK);
            mlist = nullptr; mcnt = 0;
            m_ok = m_ok && (fly_store_memory_search(estore, "claude-sonnet", 5, &mlist, &mcnt) == FLY_OK && mcnt == 1);
            fly_memory_record_array_free(mlist, mcnt);
            mlist = nullptr; mcnt = 0;
            m_ok = m_ok && (fly_store_memory_search(estore, "foo:bar NOT !!!", 5, &mlist, &mcnt) == FLY_OK);
            fly_memory_record_array_free(mlist, mcnt);
            m_ok = m_ok && (fly_store_memory_del(estore, "global", "model_hint") == FLY_OK);
            m_ok = m_ok && (fly_store_memory_del(estore, "global", "build_cmd") == FLY_OK);
            fly_store_close(estore);
        }
        /* TOML multiline array parse + filtered round-trip preservation check. */
        bool t_ok = false;
        {
            const char *sample =
                "daily_budget_usd = 2.5\n"
                "tool_mode = \"ask\"\n"
                "[mcp]\n"
                "commands = [\n"
                "    \"demo=python3 m.py\", # comment\n"
                "]\n"
                "[lsp]\n"
                "commands = [\"c=clangd\"]\n"
                "[web.search]\n"
                "provider = \"brave\"\n";
            fly_toml_doc_t td = {};
            char terr[128] = { 0 };
            if (fly_toml_parse(&td, sample, strlen(sample), terr, sizeof(terr)) == FLY_OK) {
                FILE *tf = tmpfile();
                if (tf) {
                    fly_toml_write_filtered(&td, tf, persist_skip_managed_key);
                    long sz = ftell(tf);
                    if (sz > 0) {
                        rewind(tf);
                        char *buf = calloc((size_t)sz + 1u, 1u);
                        if (buf && fread(buf, 1, (size_t)sz, tf) == (size_t)sz) {
                            t_ok = (strstr(buf, "daily_budget_usd = 2.5") != nullptr) &&
                                   (strstr(buf, "[lsp]") != nullptr) &&
                                   (strstr(buf, "c=clangd") != nullptr) &&
                                   (strstr(buf, "[web.search]") != nullptr) &&
                                   (strstr(buf, "[mcp]") == nullptr);
                        }
                        free(buf);
                    }
                    fclose(tf);
                }
                const fly_toml_val_t *mc = fly_toml_get(&td, "mcp.commands");
                t_ok = t_ok && (mc != nullptr && mc->kind == FLY_TOML_ARRAY && mc->as.array.len == 1);
                fly_toml_destroy(&td);
            }
        }
        char greason[128] = { 0 };
        bool b_deny = !fly_guardrails_check_tool(nullptr, "bash", "{\"command\":\"rm -rf /\"}", greason, sizeof(greason));
        bool b_allow = fly_guardrails_check_tool(nullptr, "bash", "{\"command\":\"ls -la\"}", greason, sizeof(greason));
        bool p_deny = !fly_guardrails_check_tool(nullptr, "write", "{\"path\":\".env\"}", greason, sizeof(greason));
        char secret_buf[] = "token=sk-1234567890abcdef1234 ok";
        size_t red = fly_guardrails_redact_secrets(secret_buf, strlen(secret_buf));
        g_ok = b_deny && b_allow && p_deny && (red == 1) && (strstr(secret_buf, "1234567890") == nullptr);
        eco_ok = p_ok && m_ok && t_ok && g_ok;
    }
    bool log_ok = false;
    {
        fly_log_clear();
        FLY_LOGI("test", "first");
        FLY_LOGW("test", "second");
        fly_log_entry_t lsnap[4];
        size_t ln = fly_log_snapshot(lsnap, 4);
        log_ok = (ln == 2 && lsnap[0].level == FLY_LOG_WARN && strcmp(lsnap[0].msg, "second") == 0 && strcmp(lsnap[1].msg, "first") == 0);
        fly_log_clear();
    }
    printf("  ecosystem   plan/memory FTS5/TOML/guardrails %s\n", eco_ok ? "ok" : "FAILED");
    bool hot_ok = selftest_hot_reload_owners();
    printf("  debug_log   ring buffer newest-first/clear %s\n", log_ok ? "ok" : "FAILED");
    printf("  hot_reload  owner unregister + dylib ready %s\n", hot_ok ? "ok" : "FAILED");
    if (!log_ok) failed++;
    if (!hot_ok) failed++;
    if (!eco_ok) failed++;

    fly_doc_hit_t *dhits = nullptr;
    size_t dcnt = 0;
    bool docs_ok = (fly_docs_count() >= 5) &&
                   (fly_docs_find("docs/commands.md") != nullptr) &&
                   (fly_docs_search("web_search brave", 5, &dhits, &dcnt) == FLY_OK && dcnt > 0);
    free(dhits);
    printf("  docs        embedded (%zu docs, %zu chunks) + FTS5 %s\n",
           fly_docs_count(), fly_docs_chunk_count(), docs_ok ? "ok" : "FAILED");
    if (!docs_ok) failed++;

    bool top3_ok = false;
    {
        bool ck_ok = false;
        fly_store_t *cstore = nullptr;
        if (fly_store_open(":memory:", &cstore) == FLY_OK && cstore) {
            char eout[64] = { 0 }, cout[256] = { 0 }, tout[64] = { 0 };
            bool s1 = (fly_store_checkpoint_set(cstore, "ck-s1", "ck-e1", "/tmp/proj", "0123456789abcdef0123456789abcdef01234567") == FLY_OK);
            bool g1 = (fly_store_checkpoint_get(cstore, "ck-e1", cout, sizeof(cout), tout) == FLY_OK &&
                       strcmp(cout, "/tmp/proj") == 0 && strncmp(tout, "0123456789", 10) == 0);
            bool l1 = (fly_store_checkpoint_latest(cstore, "ck-s1", eout, cout, sizeof(cout), tout) == FLY_OK &&
                       strcmp(eout, "ck-e1") == 0);
            fly_store_close(cstore);
            ck_ok = s1 && g1 && l1;
        }
        fly_context_stats_t cs = {};
        fly_runtime_context_stats(nullptr, &cs);
        bool cs_ok = (cs.total_tokens == 0 && cs.user_tokens == 0 && cs.tool_tokens == 0);
        fly_buf_t rmb;
        fly_buf_init(&rmb);
        bool rm_ok = (fly_repomap_build("src/core", 16, 4096, &rmb) == FLY_OK && rmb.len > 0);
        fly_buf_free(&rmb);
        /* End-to-end temp-git-repo test for shadow-git checkpoints and worktree lifecycle. */
        bool git_e2e_ok = false;
        {
            char gdir[128];
            snprintf(gdir, sizeof(gdir), "/tmp/fly_selftest_git_%ld", (long)getpid());
            char cmd[640];
            snprintf(cmd, sizeof(cmd),
                     "rm -rf '%s' && mkdir -p '%s' && git -C '%s' init -q && "
                     "git -C '%s' config user.email t@t && git -C '%s' config user.name t && "
                     "printf 'hello\\n' > '%s/a.txt' && git -C '%s' add a.txt && "
                     "git -C '%s' commit -q -m init",
                     gdir, gdir, gdir, gdir, gdir, gdir, gdir, gdir);
            if (system(cmd) == 0) {
                char tree_sha[64] = { 0 }, errb[192] = { 0 };
                bool c_ok = (fly_checkpoint_capture(gdir, tree_sha) == FLY_OK && strlen(tree_sha) >= 7);
                char af[160];
                snprintf(af, sizeof(af), "%s/a.txt", gdir);
                FILE *f = fopen(af, "wb");
                if (f) { fputs("modified\n", f); fclose(f); }
                fly_buf_t ds;
                fly_buf_init(&ds);
                bool d_ok = (fly_checkpoint_diff_stat(gdir, tree_sha, &ds) == FLY_OK && ds.len > 0);
                fly_buf_free(&ds);
                bool r_ok = (fly_checkpoint_restore(gdir, tree_sha, errb, sizeof(errb)) == FLY_OK);
                char rbuf[32] = { 0 };
                FILE *rf = fopen(af, "rb");
                if (rf) { (void)fread(rbuf, 1, sizeof(rbuf) - 1, rf); fclose(rf); }
                bool v_ok = (strncmp(rbuf, "hello", 5) == 0);

                char wtp[512] = { 0 }, wtb[64] = { 0 };
                bool wc_ok = (fly_worktree_create(gdir, "t1", wtp, sizeof(wtp), wtb, sizeof(wtb), errb, sizeof(errb)) == FLY_OK);
                fly_buf_t wd;
                fly_buf_init(&wd);
                bool wd_ok = wc_ok && (fly_worktree_diff(wtp, &wd) == FLY_OK);
                fly_buf_free(&wd);
                bool wr_ok = wc_ok && (fly_worktree_remove(gdir, wtp, wtb, errb, sizeof(errb)) == FLY_OK);
                git_e2e_ok = c_ok && d_ok && r_ok && v_ok && wc_ok && wd_ok && wr_ok;
            }
            snprintf(cmd, sizeof(cmd), "rm -rf '%s'", gdir);
            (void)system(cmd);
        }
        top3_ok = ck_ok && cs_ok && rm_ok && git_e2e_ok;
    }
    printf("  top3        checkpoint/worktree git e2e + stats + repomap %s\n", top3_ok ? "ok" : "FAILED");
    if (!top3_ok) failed++;

    bool app_ok = false;
    {
        fly_host_ext_state_t *ast = fly_host_ext_create();
        fly_api_t aapi = {};
        if (ast) {
            fly_host_ext_bind_api(&aapi, ast);
            extern const fly_module_t fly_mod_mini_repo_dash;
            void *mstate = nullptr;
            if (fly_mod_mini_repo_dash.init && fly_mod_mini_repo_dash.init(&aapi, &mstate) == FLY_OK) {
                const fly_ui_widget_def_t *wd = fly_host_ui_widget_find(ast, "repo-pulse");
                if (wd && wd->render_json && wd->on_action) {
                    fly_buf_t j1, j2;
                    fly_buf_init(&j1);
                    fly_buf_init(&j2);
                    if (wd->render_json("", wd->user_ctx, &j1) == FLY_OK && j1.len > 0) {
                        char werr[128] = { 0 };
                        fly_widget_tree_t *wt1 = fly_widget_parse(j1.data, j1.len, werr, sizeof(werr));
                        const char *act = "{\"type\":\"widget_action\",\"action\":\"refresh\",\"values\":{\"scope\":\"GUI\",\"show_spark\":false}}";
                        if (wt1 && wd->on_action(act, wd->user_ctx, &j2) == FLY_OK && j2.len > 0) {
                            fly_widget_tree_t *wt2 = fly_widget_parse(j2.data, j2.len, werr, sizeof(werr));
                            if (wt2 && strstr(j2.data, "\"GUI — ") != nullptr &&
                                strstr(j2.data, "\"type\":\"sparkline\"") == nullptr) {
                                app_ok = true;
                            } else if (!wt2) {
                                fprintf(stderr, "  mini_apps wt2 parse err: %s\n", werr);
                            }
                            fly_widget_tree_free(wt2);
                        } else if (!wt1) {
                            fprintf(stderr, "  mini_apps wt1 parse err: %s\n", werr);
                        }
                        fly_widget_tree_free(wt1);
                    }
                    fly_buf_free(&j1);
                    fly_buf_free(&j2);
                }
            }
            fly_host_ext_destroy(ast);
        }
    }
    printf("  mini_apps   FLY_MOD_UI repo-pulse render+on_action %s\n", app_ok ? "ok" : "FAILED");
    if (!app_ok) failed++;

    char tbuf[128] = { 0 };
    bool title_ok = true;
    title_ok = title_ok && (fly_title_sanitize("  \"Fix SQLite WAL locking.\"  ", tbuf, sizeof(tbuf)) == FLY_OK &&
                            strcmp(tbuf, "Fix SQLite WAL locking") == 0);
    title_ok = title_ok && (fly_title_sanitize("\n\nTitle: **Kannada HarfBuzz Fix**\nExtra text", tbuf, sizeof(tbuf)) == FLY_OK &&
                            strcmp(tbuf, "Kannada HarfBuzz Fix") == 0);
    title_ok = title_ok && (fly_title_sanitize("   \"\"   \n", tbuf, sizeof(tbuf)) == FLY_ERR_NOT_FOUND);
    const char *indic_long = "ಕನ್ನಡ ಫಾಂಟ್ ಶೇಪಿಂಗ್ ಮತ್ತು ರೆಂಡರಿಂಗ್ ಸರಿಪಡಿಸುವಿಕೆ ಹಾಗೂ ಪರೀಕ್ಷೆ";
    title_ok = title_ok && (fly_title_sanitize(indic_long, tbuf, sizeof(tbuf)) == FLY_OK && tbuf[0] != '\0');
    {
        /* Verify UTF-8 validity (no split multi-byte sequence). */
        size_t ti = 0, tlen = strlen(tbuf);
        while (ti < tlen) {
            unsigned char c = (unsigned char)tbuf[ti];
            size_t step = 1;
            if ((c & 0xE0u) == 0xC0u) step = 2;
            else if ((c & 0xF0u) == 0xE0u) step = 3;
            else if ((c & 0xF8u) == 0xF0u) step = 4;
            if (ti + step > tlen) { title_ok = false; break; }
            ti += step;
        }
    }
    printf("  title       sanitize + prefix strip + Indic UTF-8 %s\n", title_ok ? "ok" : "FAILED");
    if (!title_ok) failed++;

    char *b64 = nullptr;
    size_t b64_len = 0;
    bool b64_ok = (fly_base64_encode((const uint8_t *)"fly!", 4, &b64, &b64_len) == FLY_OK &&
                   b64 && b64_len == 8 && strcmp(b64, "Zmx5IQ==") == 0);
    free(b64);
    printf("  vision_b64  pure-C23 base64 encode %s\n", b64_ok ? "ok" : "FAILED");
    if (!b64_ok) failed++;

    /* Sprint 1: AGENTS.md loading, cwd update, and SQLite session message replay */
    bool s1_ok = false;
    {
        char tdir[128];
        snprintf(tdir, sizeof(tdir), "/tmp/fly_s1_%ld", (long)getpid());
        (void)mkdir(tdir, 0700);
        if (true) {
            char agents_path[256];
            snprintf(agents_path, sizeof(agents_path), "%s/AGENTS.md", tdir);
            FILE *af = fopen(agents_path, "wb");
            if (af) { fputs("RULE: S1_TEST_MARKER\n", af); fclose(af); }
            fly_runtime_opts_t ro = { .mode = FLY_MODE_PRINT, .cwd = tdir, .no_session = true, .no_tools = true };
            fly_runtime_t rt_s1;
            if (fly_runtime_init(&rt_s1, &ro) == FLY_OK) {
                bool has_doc = rt_s1.project_doc_count >= 1 &&
                               rt_s1.system_prompt_buf &&
                               strstr(rt_s1.system_prompt_buf, "S1_TEST_MARKER") != nullptr &&
                               strstr(rt_s1.system_prompt_buf, tdir) != nullptr &&
                               strstr(rt_s1.system_prompt_buf, "coding agent") != nullptr &&
                               strstr(rt_s1.system_prompt_buf, "[meter] line") != nullptr &&
                               strstr(rt_s1.system_prompt_buf, "compacts older turns") != nullptr &&
                               strstr(rt_s1.system_prompt_buf, "Use file/shell tools") == nullptr;
                char meter[256];
                fly_runtime_format_meter(&rt_s1, meter, sizeof(meter));
                has_doc = has_doc && strstr(meter, "[meter]") != nullptr && strstr(meter, "context") != nullptr;
                fly_entry_record_t eu = {}, ea = {};
                snprintf(eu.session_id, sizeof(eu.session_id), "%s", rt_s1.session.id);
                eu.kind = FLY_ENTRY_MESSAGE; eu.role = FLY_ROLE_USER; eu.text_body = fly_heap_strdup("Remember alpha");
                bool ap1 = (fly_store_entry_append(rt_s1.store, &eu) == FLY_OK);
                snprintf(ea.session_id, sizeof(ea.session_id), "%s", rt_s1.session.id);
                snprintf(ea.parent_id, sizeof(ea.parent_id), "%s", eu.id);
                ea.kind = FLY_ENTRY_MESSAGE; ea.role = FLY_ROLE_ASSISTANT; ea.text_body = fly_heap_strdup("Got it: alpha");
                bool ap2 = (fly_store_entry_append(rt_s1.store, &ea) == FLY_OK);
                fly_entry_record_free(&eu);
                fly_entry_record_free(&ea);
                bool rep = (fly_runtime_replay_session(&rt_s1) == FLY_OK &&
                            rt_s1.agent.messages_len == 3 &&
                            rt_s1.agent.messages[0].role == FLY_ROLE_SYSTEM &&
                            rt_s1.agent.messages[1].role == FLY_ROLE_USER &&
                            rt_s1.agent.messages[2].role == FLY_ROLE_ASSISTANT);
                s1_ok = has_doc && ap1 && ap2 && rep;
                fly_runtime_destroy(&rt_s1);
            }
            remove(agents_path);
            rmdir(tdir);
        }
    }
    printf("  sprint1     AGENTS.md + cwd prompt + session replay %s\n", s1_ok ? "ok" : "FAILED");
    if (!s1_ok) failed++;

    /* Sprint 2: token estimation + offline compaction + SQLite compaction entry */
    bool s2_ok = false;
    {
        fly_runtime_opts_t ro = { .mode = FLY_MODE_PRINT, .cwd = "/tmp", .no_session = true, .no_tools = true };
        fly_runtime_t rt_s2;
        if (fly_runtime_init(&rt_s2, &ro) == FLY_OK) {
            for (int m = 0; m < 6; m++) {
                fly_entry_record_t er = {};
                snprintf(er.session_id, sizeof(er.session_id), "%s", rt_s2.session.id);
                snprintf(er.parent_id, sizeof(er.parent_id), "%s", rt_s2.last_entry_id);
                er.kind = FLY_ENTRY_MESSAGE;
                er.role = (m % 2 == 0) ? FLY_ROLE_USER : FLY_ROLE_ASSISTANT;
                er.text_body = fly_heap_strdup("This is a moderately sized message used to test context token estimation and compaction cleanly.");
                if (fly_store_entry_append(rt_s2.store, &er) == FLY_OK) {
                    snprintf(rt_s2.last_entry_id, sizeof(rt_s2.last_entry_id), "%s", er.id);
                }
                fly_entry_record_free(&er);
            }
            (void)fly_runtime_replay_session(&rt_s2);
            uint64_t t_before = fly_runtime_estimate_context_tokens(&rt_s2);
            size_t m_before = rt_s2.agent.messages_len;
            char *csum = nullptr;
            bool cok = (fly_runtime_compact(&rt_s2, "keep details", 20u, &csum) == FLY_OK && csum && csum[0]);
            size_t m_after = rt_s2.agent.messages_len;
            free(csum);
            s2_ok = (t_before > 50u && m_before == 7 && cok && m_after < m_before && rt_s2.compact_count == 1);
            fly_runtime_destroy(&rt_s2);
        }
    }
    printf("  sprint2     token estimate + compaction + SQLite %s\n", s2_ok ? "ok" : "FAILED");
    if (!s2_ok) failed++;

    /* Sprint 3: @file mention parsing + tool_mode parsing */
    char atq[64] = { 0 };
    bool s3_ok = (find_at_mention_start("read @gui_m", 11, atq, sizeof(atq)) == 5 && strcmp(atq, "gui_m") == 0) &&
                 (find_at_mention_start("email a@b", 9, atq, sizeof(atq)) == -1) &&
                 (find_at_mention_start("@main", 5, atq, sizeof(atq)) == 0 && strcmp(atq, "main") == 0);
    printf("  sprint3     @file mention parser %s\n", s3_ok ? "ok" : "FAILED");
    if (!s3_ok) failed++;

    bool svg_fence_ok = false;
    {
        fly_block_stream_t sbs;
        fly_blocks_init(&sbs);
        const char *md_svg = "Before\n\n```SVG title=demo\n<svg width=\"40\" height=\"40\"><circle cx=\"20\" cy=\"20\" r=\"15\"/></svg>\n```\n\nAfter";
        fly_blocks_append_markdown(&sbs, md_svg);
        for (size_t i = 0; i < sbs.count; i++) {
            if (sbs.items[i].kind == FLY_BLK_SVG && sbs.items[i].text && strstr(sbs.items[i].text, "<circle") != nullptr) {
                svg_fence_ok = true;
                break;
            }
        }
        fly_blocks_destroy(&sbs);
    }
    bool prof_ok = false;
    {
        fly_runtime_t rtp;
        memset(&rtp, 0, sizeof(rtp));
        fly_runtime_opts_t po = { .mode = FLY_MODE_PRINT, .no_session = true, .no_tools = true, .provider = "anthropic", .model_id = "claude-sonnet-4-5" };
        if (fly_runtime_init(&rtp, &po) == FLY_OK) {
            bool u1 = (fly_runtime_profile_upsert(&rtp, "openrouter", "openai-completions", "https://openrouter.ai/api/v1", "openai/gpt-4o", "sk-or-test") == FLY_OK);
            bool u2 = (fly_runtime_profile_upsert(&rtp, "ollama", "openai-completions", "http://127.0.0.1:11434/v1", "llama3.2", nullptr) == FLY_OK);
            bool s1 = (fly_runtime_profile_use(&rtp, "openrouter") == FLY_OK && strcmp(rtp.active_profile, "openrouter") == 0 && strcmp(rtp.base_url_buf, "https://openrouter.ai/api/v1") == 0);
            bool d1 = (fly_runtime_profile_delete(&rtp, "openrouter") == FLY_OK && rtp.profile_count >= 1);
            bool a1 = (fly_runtime_profile_set_aux(&rtp, "ollama", "llama3.2:1b") == FLY_OK &&
                       fly_runtime_profile_use(&rtp, "ollama") == FLY_OK);
            const char *ap_m = nullptr;
            fly_runtime_resolve_aux(&rtp, nullptr, &ap_m, nullptr, nullptr);
            bool a2 = (a1 && ap_m && strcmp(ap_m, "llama3.2:1b") == 0);
            bool m1 = (fly_runtime_mcp_command_add(&rtp, "demo=echo hi") == FLY_OK && rtp.mcp_commands_len == 1 &&
                       fly_runtime_mcp_command_remove(&rtp, 0) == FLY_OK && rtp.mcp_commands_len == 0);
            fly_syntax_theme_t syn_lt, syn_dk;
            fly_syntax_resolve_theme(0, true, false, &syn_lt);
            fly_syntax_resolve_theme(0, false, true, &syn_dk);
            bool syn_ok = (syn_lt.is_light && !syn_dk.is_light && fly_syntax_theme_parse("dracula") > 0);
            fly_store_t *ps = nullptr;
            bool pg_ok = false;
            if (fly_store_open(":memory:", &ps) == FLY_OK) {
                fly_session_record_t sr, sr2;
                (void)fly_store_session_create(ps, "/tmp", "pg-1", nullptr, &sr);
                (void)fly_store_session_set_model(ps, "pg-1", "openai-completions", "gpt-4o");
                (void)fly_store_session_set_thinking(ps, "pg-1", "high");
                bool pin_ok = (fly_store_session_get(ps, "pg-1", &sr2) == FLY_OK &&
                               strcmp(sr2.model_id, "gpt-4o") == 0 &&
                               strcmp(sr2.thinking_level, "high") == 0);
                (void)fly_store_session_create(ps, "/tmp", "pg-2", nullptr, &sr);
                (void)fly_store_session_create(ps, "/tmp", "pg-3", nullptr, &sr);
                size_t tot = 0, pcnt = 0;
                fly_session_record_t *page = nullptr;
                pg_ok = (pin_ok && fly_store_session_count(ps, &tot) == FLY_OK && tot == 3 &&
                         fly_store_session_list_page(ps, 2, 1, &page, &pcnt) == FLY_OK && pcnt == 2);
                free(page);
                fly_store_close(ps);
            }
            prof_ok = u1 && u2 && s1 && d1 && a2 && m1 && pg_ok && syn_ok;
            fly_runtime_destroy(&rtp);
        }
    }
    bool tour_ok = fly_tour_self_test() && svg_fence_ok && prof_ok &&
                   fly_git_self_test() && fly_usage_self_test() && gui_find_self_test() &&
                   parse_style_vibe("warm") == 1 && parse_style_vibe("crisp") == 0 &&
                   fly_runtime_tool_pattern_match("bash:rm -rf,web_*", "bash", "{\"cmd\":\"rm -rf /tmp/x\"}") &&
                   !fly_runtime_tool_pattern_match("bash:rm -rf", "bash", "{\"cmd\":\"ls\"}") &&
                   fly_runtime_tool_pattern_match("web_*", "web_fetch", "{}");
    printf("  tour        steps + progress helpers %s\n", tour_ok ? "ok" : "FAILED");
    if (!tour_ok) failed++;

    bool theme_ok = selftest_theme();
    printf("  theme       text contrast, status colors, setup state %s\n", theme_ok ? "ok" : "FAILED");
    if (!theme_ok) failed++;
    bool flow_ok = selftest_flow();
    bool ws_ok = selftest_workspaces();
    printf("  workspaces  CRUD, defaults inheritance, ws: switcher, ON DELETE SET NULL %s\n", ws_ok ? "ok" : "FAILED");
    if (!ws_ok) failed++;
    bool xray_ok = selftest_xray();
    printf("  xray        in-memory trace ring, B/C/A order, drawer layout %s\n", xray_ok ? "ok" : "FAILED");
    if (!xray_ok) failed++;
    bool window_ok = selftest_window();
    printf("  window      long sessions, steady scrolling, history file %s\n", window_ok ? "ok" : "FAILED");
    flow_ok = flow_ok && window_ok;
    printf("  flow        tool cards, palette ranking, drafts, scroll follow %s\n", flow_ok ? "ok" : "FAILED");
    if (!flow_ok) failed++;
    bool allow_ok = selftest_allow();
    printf("  allow       unasked commands, saved rules, MCP asks, tool_allow %s\n", allow_ok ? "ok" : "FAILED");
    if (!allow_ok) failed++;
    bool trust_ok = selftest_trust();
    printf("  trust       approvals, pane stop, focus, worktree merge, undo %s\n", trust_ok ? "ok" : "FAILED");
    if (!trust_ok) failed++;

    fly_text_destroy(&te);
    if (failed > 0) return 1;
    printf("[GUI G1] ALL SELF-TESTS PASSED\n");
    return 0;
}


/* ------------------------------------------------------------------------- */
/* Agent event hook & background worker.                                     */
/* ------------------------------------------------------------------------- */

static void gui_agent_event_cb(const fly_agent_event_t *ev, void *ctx) {
    gui_app_t *app = (gui_app_t *)ctx;
    switch (ev->kind) {
        case FLY_AGENT_EV_MESSAGE_UPDATE:
            if (ev->assistant_event != nullptr) {
                const fly_assistant_event_t *ae = ev->assistant_event;
                if (ae->kind == FLY_AEV_TEXT_DELTA && ae->delta != nullptr) {
                    ui_ev_push(&app->evq, UI_EV_TEXT_DELTA, nullptr, ae->delta, false);
                } else if (ae->kind == FLY_AEV_THINKING_DELTA && ae->delta != nullptr) {
                    ui_ev_push(&app->evq, UI_EV_THINKING_DELTA, nullptr, ae->delta, false);
                } else if (ae->kind == FLY_AEV_ERROR && ae->delta != nullptr) {
                    ui_ev_push(&app->evq, UI_EV_ERROR, "Provider Error", ae->delta, true);
                }
            }
            break;
        case FLY_AGENT_EV_TOOL_EXEC_START:
            ui_ev_push_id(&app->evq, UI_EV_TOOL_START, ev->tool_name ? ev->tool_name : "tool", ev->tool_call_id, ev->args_json, false);
            break;
        case FLY_AGENT_EV_TOOL_EXEC_UPDATE: {
            const char *body = nullptr;
            if (ev->result && ev->result->content_len > 0 && ev->result->content[0].kind == FLY_CONTENT_TEXT) {
                body = ev->result->content[0].as.text.text;
            }
            if (body) ui_ev_push_id(&app->evq, UI_EV_TOOL_UPDATE, ev->tool_name ? ev->tool_name : "tool", ev->tool_call_id, body, false);
            break;
        }
        case FLY_AGENT_EV_TOOL_EXEC_END: {
            const char *body = nullptr;
            if (ev->result && ev->result->content_len > 0 && ev->result->content[0].kind == FLY_CONTENT_TEXT) {
                body = ev->result->content[0].as.text.text;
            }
            ui_ev_push_id(&app->evq, UI_EV_TOOL_END, ev->tool_name ? ev->tool_name : "tool", ev->tool_call_id, body, ev->is_error);
            break;
        }
        default:
            break;
    }
}

static bool approval_dead(const gui_app_t *app, int slot) {
    return app->approval_closing || app->approval_abort[slot + 1];
}

/* Runs on an agent thread and blocks it until the user decides, the agent is stopped, or fly quits. */
static int gui_approve_tool_cb(const fly_approval_req_t *req, void *ctx) {
    const approval_ctx_t *ac = (const approval_ctx_t *)ctx;
    gui_app_t *app = ac ? ac->app : nullptr;
    if (!app || !app->approval_sync_init) return FLY_APPROVE_NO;
    const char *tool = req->tool ? req->tool : "tool";
    char *text = fly_tool_describe(tool, req->args_json ? req->args_json : "{}");
    if (!text) return FLY_APPROVE_NO;

    pthread_mutex_lock(&app->approval_mu);
    while (app->approval_busy && !approval_dead(app, ac->slot)) pthread_cond_wait(&app->approval_cv, &app->approval_mu);
    if (approval_dead(app, ac->slot)) {
        pthread_mutex_unlock(&app->approval_mu);
        free(text);
        return FLY_APPROVE_NO;
    }
    app->approval_busy = true;
    app->approval_decided = false;
    app->approval_answer = FLY_APPROVE_NO;
    app->approval_slot = ac->slot;
    app->approval_text = text;
    snprintf(app->approval_tool, sizeof(app->approval_tool), "%s", tool);
    snprintf(app->approval_cwd, sizeof(app->approval_cwd), "%s", req->cwd ? req->cwd : "");
    snprintf(app->approval_prefix, sizeof(app->approval_prefix), "%s", req->prefix ? req->prefix : "");
    app->approval_can_exact = req->can_exact;
    app->approval_can_tool = req->can_tool;
    app->approval_unconfined = req->unconfined;
    pthread_mutex_unlock(&app->approval_mu);

    ui_ev_push(&app->evq, UI_EV_APPROVAL_REQ, nullptr, nullptr, false);

    pthread_mutex_lock(&app->approval_mu);
    while (!app->approval_decided && !approval_dead(app, ac->slot)) pthread_cond_wait(&app->approval_cv, &app->approval_mu);
    int answer = app->approval_decided && !approval_dead(app, ac->slot) ? app->approval_answer : FLY_APPROVE_NO;
    app->approval_text = nullptr;
    app->approval_busy = false;
    pthread_cond_broadcast(&app->approval_cv);
    pthread_mutex_unlock(&app->approval_mu);
    free(text);
    return answer;
}

static void gui_tool_allowed_cb(const char *tool_call_id, const char *why, void *ctx) {
    const approval_ctx_t *ac = (const approval_ctx_t *)ctx;
    char slot[8] = "";
    if (ac->slot >= 0) snprintf(slot, sizeof(slot), "%d", ac->slot);
    ui_ev_push_id(&ac->app->evq, UI_EV_TOOL_ALLOWED, slot, tool_call_id, why, false);
}

/* Must run before the waiting agent is woken: it frees approval_text. */
static void approval_hide(gui_app_t *app) {
    app->show_approval = false;
    free(app->approval_lines);
    app->approval_lines = nullptr;
    app->approval_line_count = 0;
}

static void approval_show_pending(gui_app_t *app) {
    pthread_mutex_lock(&app->approval_mu);
    bool live = app->approval_busy && !app->approval_decided && !approval_dead(app, app->approval_slot);
    pthread_mutex_unlock(&app->approval_mu);
    if (!live) return; /* stopped before we got here */
    app->approval_session_only = false;
    approval_hide(app);
    fly_text_wrap(&app->te, app->approval_text, strlen(app->approval_text), FLY_FONT_MONO, 12, FLY_APPROVAL_W - 60.0f,
                  &app->approval_lines, &app->approval_line_count);
    app->show_approval = true;
    Clay_ScrollContainerData sc = Clay_GetScrollContainerData(CLAY_ID("ApprovalBody"));
    if (sc.found && sc.scrollPosition) sc.scrollPosition->y = 0.0f;
    snprintf(app->status_msg, sizeof(app->status_msg), "Waiting for approval: %s", app->approval_tool);
}

static void tour_mark(gui_app_t *app, fly_tour_idx_t step) {
    if (fly_tour_is_done(app->tour_done_mask, step)) return;
    app->tour_done_mask = fly_tour_mark_done(app->tour_done_mask, step);
    if (app->window) fly_tour_save_progress(app->tour_done_mask); /* self-tests have no window */
    if (app->tour_active_idx == (size_t)step && step < FLY_TOUR_COMMIT) app->tour_active_idx++;
}

static void resolve_tool_approval(gui_app_t *app, int answer) { /* fly_approval_t */
    if (!app || !app->show_approval) return;
    approval_hide(app);
    tour_mark(app, FLY_TOUR_APPROVE);
    if (app->remote_approval_id[0] && app->remote_conn) {
        char rid[32];
        snprintf(rid, sizeof(rid), "%s", app->remote_approval_id);
        app->remote_approval_id[0] = '\0';
        pthread_mutex_lock(&app->approval_mu);
        app->approval_busy = false;
        app->approval_decided = true;
        pthread_mutex_unlock(&app->approval_mu);
        (void)fly_remote_approve(app->remote_conn, rid, answer);
        snprintf(app->status_msg, sizeof(app->status_msg),
                 answer == FLY_APPROVE_NO ? "Denied remote %s" : answer == FLY_APPROVE_ONCE ? "Allowed remote %s" : "Allowed remote %s (rule saved remotely)",
                 app->approval_tool);
        return;
    }
    pthread_mutex_lock(&app->approval_mu);
    snprintf(app->status_msg, sizeof(app->status_msg), answer == FLY_APPROVE_NO ? "Denied %s" : answer == FLY_APPROVE_ONCE ? "Allowed %s" : "Always allowed. /allow lists and removes rules.",
             app->approval_tool);
    app->approval_answer = answer;
    app->approval_decided = true;
    pthread_cond_broadcast(&app->approval_cv);
    pthread_mutex_unlock(&app->approval_mu);
}

/* Deny whatever `slot` is (or will be) asking for. */
static void approval_cancel(gui_app_t *app, int slot) {
    if (!app->approval_sync_init) return;
    pthread_mutex_lock(&app->approval_mu);
    if (app->show_approval && app->approval_slot == slot) approval_hide(app);
    app->approval_abort[slot + 1] = true;
    pthread_cond_broadcast(&app->approval_cv);
    pthread_mutex_unlock(&app->approval_mu);
}

static void approval_rearm(gui_app_t *app, int slot) {
    if (!app->approval_sync_init) return;
    pthread_mutex_lock(&app->approval_mu);
    app->approval_abort[slot + 1] = false;
    pthread_mutex_unlock(&app->approval_mu);
}

/* 1 = allow, -1 = deny, 0 = not ours. Plain Enter is left to the composer so typing can never approve. */
static int approval_key(SDL_Keycode key, SDL_Keymod mod, bool repeat) {
    if (repeat) return 0;
    if (key == SDLK_ESCAPE) return -1;
    bool chord = (mod & (SDL_KMOD_GUI | SDL_KMOD_CTRL)) != 0 && (mod & (SDL_KMOD_SHIFT | SDL_KMOD_ALT)) == 0;
    return (chord && (key == SDLK_RETURN || key == SDLK_KP_ENTER)) ? 1 : 0;
}

static bool stop_pane(gui_app_t *app, int s) {
    if (s < 0 || s >= 4 || !app->qworkers[s].running) return false;
    if (app->qworkers[s].mu_init) {
        pthread_mutex_lock(&app->qworkers[s].mu);
        app->qworkers[s].abort_req = true;
        if (app->qworkers[s].live_rt) fly_agent_abort(&app->qworkers[s].live_rt->agent);
        pthread_mutex_unlock(&app->qworkers[s].mu);
    }
    approval_cancel(app, s);
    snprintf(app->status_msg, sizeof(app->status_msg), "Stopping pane %d...", s + 1);
    return true;
}

static int bg_find_slot_by_sid(const gui_app_t *app, const char *sid) {
    if (!app || !sid || !sid[0]) return -1;
    for (int i = 0; i < FLY_BG_MAX; i++) {
        if (app->bg[i].running && strcmp(app->bg[i].session_id, sid) == 0) return i;
    }
    return -1;
}

static bool any_bg_running(const gui_app_t *app) {
    if (!app) return false;
    for (int i = 0; i < FLY_BG_MAX; i++) if (app->bg[i].running) return true;
    return false;
}

static void bg_detach_current(gui_app_t *app) {
    if (!app || !app->rt) return;
    int s = bg_find_slot_by_sid(app, app->rt->session.id);
    if (s < 0) return;
    fly_blocks_destroy(&app->bg[s].blocks);
    app->bg[s].blocks = app->blocks;
    memset(&app->blocks, 0, sizeof(app->blocks));
    app->bg[s].prose_blk_id = app->active_prose_id;
    app->bg[s].think_blk_id = app->active_think_id;
    app->bg[s].start_ms = app->stream_start_ms;
    app->bg[s].chars = app->stream_chars;
    app->active_prose_id = 0;
    app->active_think_id = 0;
    app->pinned_block_id = 0;
    app->selected_block_id = 0;
    app->copy_flash_kind = COPY_FLASH_NONE;
    app->stream_clear_at = 0;
    app->is_streaming = app->shell_running;
}

static bool bg_reattach_current(gui_app_t *app) {
    if (!app || !app->rt) return false;
    int s = bg_find_slot_by_sid(app, app->rt->session.id);
    if (s < 0) {
        app->is_streaming = app->shell_running;
        return false;
    }
    fly_blocks_destroy(&app->blocks);
    app->blocks = app->bg[s].blocks;
    memset(&app->bg[s].blocks, 0, sizeof(app->bg[s].blocks));
    app->active_prose_id = app->bg[s].prose_blk_id;
    app->active_think_id = app->bg[s].think_blk_id;
    app->stream_start_ms = app->bg[s].start_ms;
    app->stream_chars = app->bg[s].chars;
    app->is_streaming = true;
    return true;
}

static fly_block_stream_t *bg_target_blocks(gui_app_t *app, const char *sid, uint32_t **out_prose, uint32_t **out_think, bool *out_active) {
    bool is_active = (!sid || !sid[0] || (app->rt && strcmp(app->rt->session.id, sid) == 0));
    if (out_active) *out_active = is_active;
    if (is_active) {
        if (out_prose) *out_prose = &app->active_prose_id;
        if (out_think) *out_think = &app->active_think_id;
        return &app->blocks;
    }
    int s = bg_find_slot_by_sid(app, sid);
    if (s < 0) return nullptr;
    if (out_prose) *out_prose = &app->bg[s].prose_blk_id;
    if (out_think) *out_think = &app->bg[s].think_blk_id;
    return &app->bg[s].blocks;
}

static bool stop_bg_slot(gui_app_t *app, int i) {
    if (!app || i < 0 || i >= FLY_BG_MAX || !app->bg[i].running) return false;
    if (app->bg[i].mu_init) {
        pthread_mutex_lock(&app->bg[i].mu);
        app->bg[i].abort_req = true;
        if (app->bg[i].live_rt) fly_agent_abort(&app->bg[i].live_rt->agent);
        pthread_mutex_unlock(&app->bg[i].mu);
    }
    approval_cancel(app, app->bg[i].slot);
    snprintf(app->status_msg, sizeof(app->status_msg), "Stopping...");
    return true;
}

static bool stop_main(gui_app_t *app) {
    if (app->rt) {
        int bs = bg_find_slot_by_sid(app, app->rt->session.id);
        if (bs >= 0) return stop_bg_slot(app, bs);
    }
    if (!app->is_streaming) return false;
    app->main_stopped = true;
    if (app->remote_conn != nullptr) {
        if (app->remote_approval_id[0]) {
            (void)fly_remote_approve(app->remote_conn, app->remote_approval_id, FLY_APPROVE_NO);
            app->remote_approval_id[0] = '\0';
            approval_hide(app);
            pthread_mutex_lock(&app->approval_mu);
            app->approval_busy = false;
            pthread_mutex_unlock(&app->approval_mu);
        }
        (void)fly_remote_abort(app->remote_conn);
        snprintf(app->status_msg, sizeof(app->status_msg), "Stopping remote...");
        return true;
    }
    fly_agent_abort(&app->rt->agent);
    approval_cancel(app, -1);
    snprintf(app->status_msg, sizeof(app->status_msg), "Stopping...");
    return true;
}

static bool stop_active(gui_app_t *app) {
    return stop_pane(app, active_live_pane(app)) || stop_main(app);
}

static int stop_all(gui_app_t *app) {
    int n = stop_main(app) ? 1 : 0;
    for (int i = 0; i < FLY_BG_MAX; i++) n += stop_bg_slot(app, i) ? 1 : 0;
    for (int s = 0; s < 4; s++) n += stop_pane(app, s) ? 1 : 0;
    return n;
}

/* Focus left on a field that is no longer on screen would swallow typing; send it back to the composer. */
static void normalize_focus(gui_app_t *app) {
    bool ok = true;
    switch (app->focus) {
        case FOCUS_CFG_MODEL: case FOCUS_CFG_AUX: case FOCUS_CFG_URL: case FOCUS_CFG_KEY: case FOCUS_CFG_NAME:
            ok = settings_open(app) && app->cfg_tab == 0; break;
        case FOCUS_CFG_MCP:    ok = settings_open(app) && app->cfg_tab == 3; break;
        case FOCUS_CFG_REM_NAME:
        case FOCUS_CFG_REM_HOST:
        case FOCUS_CFG_REM_PORT:
        case FOCUS_CFG_REM_BIN:
            ok = settings_open(app) && app->cfg_tab == 4; break;
        case FOCUS_PALETTE:    ok = app->show_palette; break;
        case FOCUS_MODELS:     ok = app->show_models; break;
        case FOCUS_EXP_DIR: case FOCUS_EXP_NAME: ok = app->show_export; break;
        case FOCUS_RENAME:     ok = app->show_rename; break;
        case FOCUS_GIT_COMMIT: ok = app->show_drawer && app->drawer_mode == 2; break;
        case FOCUS_FIND:       ok = app->find.open; break;
        case FOCUS_COMPOSER:   break;
    }
    if (!ok) {
        app->focus = FOCUS_COMPOSER;
        app->input_sel_active = false;
    }
}

/* @file mention helper: finds active "@token" ending at caret (returns start byte or -1). */
int find_at_mention_start(const char *buf, size_t caret, char *out_query, size_t qcap) {
    if (!buf || caret == 0) return -1;
    size_t i = caret;
    while (i > 0) {
        char c = buf[i - 1];
        if (c == '@') {
            if (i == 1 || buf[i - 2] == ' ' || buf[i - 2] == '\n' || buf[i - 2] == '\t') {
                size_t ql = caret - i;
                if (ql >= qcap) ql = qcap - 1;
                if (out_query && qcap > 0) {
                    memcpy(out_query, buf + i, ql);
                    out_query[ql] = '\0';
                }
                return (int)(i - 1);
            }
            return -1;
        }
        if (c == ' ' || c == '\n' || c == '\t') return -1;
        i--;
    }
    return -1;
}

typedef struct {
    char   root[1024];
    char **items;
    size_t count, cap;
    uint64_t at_ms;
} file_list_t;

static void file_list_walk(file_list_t *fl, const char *dir_path, int depth) {
    if (depth > 5 || fl->count >= 20000) return;
    DIR *dp = opendir(dir_path);
    if (!dp) return;
    struct dirent *de;
    while ((de = readdir(dp)) != nullptr && fl->count < 20000) {
        const char *nm = de->d_name;
        if (strcmp(nm, ".") == 0 || strcmp(nm, "..") == 0 || strcmp(nm, ".git") == 0 ||
            strcmp(nm, "build") == 0 || strcmp(nm, "node_modules") == 0 || strcmp(nm, "__pycache__") == 0) {
            continue;
        }
        char full[1152];
        int n = snprintf(full, sizeof(full), "%s/%s", dir_path, nm);
        if (n <= 0 || (size_t)n >= sizeof(full)) continue;
        bool is_dir = de->d_type == DT_DIR, is_reg = de->d_type == DT_REG;
        if (de->d_type == DT_UNKNOWN) { /* some filesystems don't say */
            struct stat st;
            if (lstat(full, &st) != 0) continue;
            is_dir = S_ISDIR(st.st_mode);
            is_reg = S_ISREG(st.st_mode);
        }
        if (is_dir) { file_list_walk(fl, full, depth + 1); continue; }
        if (!is_reg) continue;
        if (fl->count == fl->cap) {
            size_t ncap = fl->cap ? fl->cap * 2 : 1024;
            char **ni = realloc(fl->items, ncap * sizeof(*ni));
            if (!ni) break;
            fl->items = ni;
            fl->cap = ncap;
        }
        char *rel = strdup(full + strlen(fl->root) + 1);
        if (rel) fl->items[fl->count++] = rel;
    }
    closedir(dp);
}

/* Called several times per frame while the @ popup is open, so the walk is kept for 10 seconds.
 * shortcut: the walk itself runs on the UI thread, move it to a worker if big repos hitch. */
int collect_at_files(const gui_app_t *app, const char *query, char out[][128], int max_items) {
    static file_list_t fl; /* UI thread only */
    if (!app || !app->rt || !app->rt->cwd[0] || strcmp(app->rt->cwd, "/") == 0) return 0;
    uint64_t now = fly_monotonic_ms();
    if (strcmp(fl.root, app->rt->cwd) != 0 || now - fl.at_ms > 10000u) {
        for (size_t i = 0; i < fl.count; i++) free(fl.items[i]);
        fl.count = 0;
        snprintf(fl.root, sizeof(fl.root), "%s", app->rt->cwd);
        file_list_walk(&fl, fl.root, 0);
        fl.at_ms = fly_monotonic_ms();
    }
    int n = 0;
    for (size_t i = 0; i < fl.count && n < max_items; i++) {
        if (!query || !query[0] || str_contains_ci(fl.items[i], query)) snprintf(out[n++], 128, "%s", fl.items[i]);
    }
    return n;
}

bool file_menu_active(const gui_app_t *app) {
    if (!app || app->focus != FOCUS_COMPOSER || app->file_pop_dismissed ||
        app->show_palette || app->show_export) {
        return false;
    }
    char q[128] = { 0 };
    return find_at_mention_start(app->input_buf, app->input_caret, q, sizeof(q)) >= 0;
}

static void apply_at_file(gui_app_t *app, const char *rel_path) {
    if (!app || !rel_path) return;
    char q[128] = { 0 };
    int start = find_at_mention_start(app->input_buf, app->input_caret, q, sizeof(q));
    if (start < 0) return;
    size_t s = (size_t)start;
    size_t e = app->input_caret;
    size_t rlen = strlen(rel_path);
    size_t tail = app->input_len - e;
    if (s + rlen + 1 + tail >= sizeof(app->input_buf)) return;
    memmove(app->input_buf + s + rlen + 1, app->input_buf + e, tail + 1);
    memcpy(app->input_buf + s, rel_path, rlen);
    app->input_buf[s + rlen] = ' ';
    app->input_len = s + rlen + 1 + tail;
    app->input_caret = s + rlen + 1;
    app->file_pop_sel = 0;
    app->file_pop_dismissed = false;
}

static void *compact_worker_main(void *arg) {
    gui_app_t *app = (gui_app_t *)arg;
    uint64_t before = fly_runtime_estimate_context_tokens(app->rt);
    char *summary = nullptr;
    fly_status_t st = fly_runtime_compact(app->rt, app->compact_focus, 0, &summary);
    char hdr[128];
    if (st == FLY_OK) {
        snprintf(hdr, sizeof(hdr), "Compacted (%llu → %llu est. tokens)", (unsigned long long)before,
                 (unsigned long long)fly_runtime_estimate_context_tokens(app->rt));
    } else {
        snprintf(hdr, sizeof(hdr), "Compact");
    }
    const char *msg = st == FLY_OK ? summary
                    : st == FLY_ERR_NOT_FOUND ? "Not enough conversation history to compact yet."
                    : fly_status_str(st);
    ui_ev_push(&app->evq, UI_EV_COMPACT_DONE, hdr, msg, st != FLY_OK);
    free(summary);
    return nullptr;
}

/* Swap between what the model got and the saved full output. */
static void toggle_full_output(gui_app_t *app, fly_ui_block_t *blk) {
    if (blk->is_running) return;
    if (!blk->other_text) {
        char *full = nullptr;
        size_t len = 0;
        fly_trunc_result_t tr = {};
        if (fly_store_output_get_cwd(app->rt->store, blk->output_id, app->rt->cwd, &full, &len) != FLY_OK) {
            snprintf(app->status_msg, sizeof(app->status_msg), "The full output is no longer saved");
            return;
        }
        fly_buf_t b;
        fly_buf_init(&b);
        /* shortcut: the start only, because every line shown is laid out each frame; page through it if that is not enough */
        fly_status_t st = fly_truncate_head(full, len, FLY_DEFAULT_MAX_LINES, 256u * 1024u, &tr);
        if (st == FLY_OK) st = fly_buf_append_cstr(&b, tr.content);
        if (st == FLY_OK && tr.truncated) st = fly_buf_append_fmt(&b, "\n\n[First %zu of %zu lines]", tr.output_lines, tr.total_lines);
        fly_trunc_result_free(&tr);
        free(full);
        if (st != FLY_OK || !b.data) { fly_buf_free(&b); return; }
        blk->other_len = b.len;
        blk->other_cap = b.cap;
        blk->other_text = fly_buf_detach(&b);
    }
    char *t = blk->text;
    size_t n = blk->len, c = blk->cap;
    blk->text = blk->other_text;
    blk->len = blk->other_len;
    blk->cap = blk->other_cap;
    blk->other_text = t;
    blk->other_len = n;
    blk->other_cap = c;
    blk->output_full = !blk->output_full;
    app->sel_active = false; /* its positions belong to the other text */
    if (app->copy_flash_kind == COPY_FLASH_SEL && app->copy_flash_id == blk->id) {
        app->copy_flash_kind = COPY_FLASH_NONE;
    }
}

static const char *tool_result_text(const fly_tool_result_t *r) {
    return r && r->content_len > 0 && r->content[0].kind == FLY_CONTENT_TEXT ? r->content[0].as.text.text : nullptr;
}

static void shell_on_update(const fly_tool_result_t *partial, void *ctx) {
    const char *t = tool_result_text(partial);
    if (t) ui_ev_push_id(&((gui_app_t *)ctx)->evq, UI_EV_TOOL_UPDATE, "bash", "shell", t, false);
}

/* `!cmd`: the user's own command, run by the same code as the bash tool. */
static void *shell_worker_main(void *arg) {
    gui_app_t *app = (gui_app_t *)arg;
    fly_tool_env_t env = { .cwd = app->shell_cwd };
    fly_agent_tool_t tool = fly_tool_bash_make(&env);
    fly_json_kv_t kv[2] = {
        { .key = "command", .key_len = 7, .val = &(fly_json_t){ .kind = FLY_JSON_STRING, .as.string = { .ptr = app->shell_cmd, .len = strlen(app->shell_cmd) } } },
        { .key = "timeout", .key_len = 7, .val = &(fly_json_t){ .kind = FLY_JSON_NUMBER, .as.number = 86400.0 } },
    };
    fly_json_t args = { .kind = FLY_JSON_OBJECT, .as.object = { .items = kv, .len = 2, .cap = 2 } };
    fly_tool_result_t res = {};
    fly_tool_exec_ctx_t ctx = {
        .tool_call_id = "shell", .tool_name = "bash", .args = &args, .cancel = &app->rt->agent.cancel,
        .on_update = shell_on_update, .update_ctx = app, .tool_ctx = &env,
    };
    fly_status_t st = tool.execute(&ctx, &res);
    const char *t = tool_result_text(&res);
    ui_ev_push_id(&app->evq, UI_EV_SHELL_DONE, "bash", "shell", t ? t : (st == FLY_OK ? "" : fly_status_str(st)), st != FLY_OK || res.is_error);
    fly_tool_result_free(&res);
    return nullptr;
}

typedef struct title_job {
    gui_app_t *app;
    char       session_id[64];
    char       provider[128];
    char       model_id[256];
    char       base_url[1024];
    char      *api_key;
    char      *excerpt;
} title_job_t;

static void title_job_free(title_job_t *job) {
    if (!job) return;
    free(job->api_key);
    free(job->excerpt);
    free(job);
}

static void *title_worker_main(void *arg) {
    title_job_t *job = (title_job_t *)arg;
    gui_app_t *app = job->app;
    char title[128] = { 0 };
    fly_status_t st = fly_runtime_summarize_title(
        app->rt,
        job->provider,
        job->model_id,
        job->base_url,
        job->api_key,
        job->session_id,
        job->excerpt,
        app->title_cancel_init ? &app->title_cancel : nullptr,
        title,
        sizeof(title)
    );
    ui_ev_push(&app->evq, UI_EV_SESSION_TITLE, job->session_id,
               (st == FLY_OK && title[0]) ? title : nullptr, st != FLY_OK);
    title_job_free(job);
    return nullptr;
}

static void update_window_title(gui_app_t *app) {
    if (!app || !app->window) return;
    if (app->rt && app->rt->session.name[0] != '\0') {
        char wtitle[320];
        snprintf(wtitle, sizeof(wtitle), "fly — %s", app->rt->session.name);
        SDL_SetWindowTitle(app->window, wtitle);
    } else {
        SDL_SetWindowTitle(app->window, "fly");
    }
}

static size_t count_user_turns(const fly_block_stream_t *bs) {
    size_t n = 0;
    if (!bs) return 0;
    for (size_t i = 0; i < bs->count; i++) {
        if (bs->items[i].kind == FLY_BLK_USER && bs->items[i].text && bs->items[i].text[0] != '\0') {
            n++;
        }
    }
    return n;
}

static void append_utf8_clamped(fly_buf_t *dst, const char *s, size_t max_bytes) {
    if (!dst || !s) return;
    size_t slen = strlen(s);
    size_t take = slen;
    if (take > max_bytes) {
        take = max_bytes;
        while (take > 0 && ((unsigned char)s[take] & 0xC0u) == 0x80u) take--;
    }
    (void)fly_buf_append(dst, s, take);
    if (take < slen) (void)fly_buf_append_cstr(dst, "...");
}

static char *build_title_excerpt(const fly_block_stream_t *bs) {
    if (!bs || bs->count == 0) return nullptr;
    fly_buf_t out;
    fly_buf_init(&out);
    int user_n = 0, asst_n = 0;
    for (size_t i = 0; i < bs->count && (user_n < 3 || asst_n < 3) && out.len < 2048u; i++) {
        const fly_ui_block_t *b = &bs->items[i];
        if (!b->text || b->text[0] == '\0') continue;
        if (b->kind == FLY_BLK_USER && user_n < 3) {
            if (b->text[0] == '/') continue;
            if (out.len > 0) (void)fly_buf_append_ch(&out, '\n');
            (void)fly_buf_append_cstr(&out, "User: ");
            append_utf8_clamped(&out, b->text, 350u);
            user_n++;
        } else if (b->kind == FLY_BLK_PROSE && asst_n < 3 && user_n > 0) {
            if (out.len > 0) (void)fly_buf_append_ch(&out, '\n');
            (void)fly_buf_append_cstr(&out, "Assistant: ");
            append_utf8_clamped(&out, b->text, 450u);
            asst_n++;
        }
    }
    if (user_n == 0 || out.len == 0) {
        fly_buf_free(&out);
        return nullptr;
    }
    return fly_buf_detach(&out);
}

static bool maybe_start_title_job(gui_app_t *app, bool force) {
    if (!app || !app->rt || app->rt->session.id[0] == '\0') return false;
    if (app->title_worker_active) return false;
    if (!force) {
        if (app->rt->session.name[0] != '\0') return false;
        if (strcmp(app->title_requested_sid, app->rt->session.id) == 0) return false;
        if (count_user_turns(&app->blocks) < 2) return false;
    }
    bool has_auth = (app->rt->api_key && app->rt->api_key[0] != '\0') || app->rt->base_url_buf[0] != '\0';
    if (!has_auth) return false;

    char *excerpt = build_title_excerpt(&app->blocks);
    if (excerpt && fly_toml_get_bool(&app->rt->config, "guardrails.redact_secrets", true)) {
        char *clean = fly_store_redact(app->rt->store, excerpt); /* the title is saved, so it must not repeat a secret */
        free(excerpt);
        excerpt = clean;
    }
    if (!excerpt) return false;

    title_job_t *job = (title_job_t *)calloc(1, sizeof(title_job_t));
    if (!job) {
        free(excerpt);
        return false;
    }
    job->app = app;
    snprintf(job->session_id, sizeof(job->session_id), "%s", app->rt->session.id);
    const char *ap = nullptr, *am = nullptr, *au = nullptr, *ak = nullptr;
    fly_runtime_resolve_aux(app->rt, &ap, &am, &au, &ak);
    snprintf(job->provider, sizeof(job->provider), "%s", ap ? ap : app->rt->provider_buf);
    snprintf(job->model_id, sizeof(job->model_id), "%s", am ? am : app->rt->model_buf);
    snprintf(job->base_url, sizeof(job->base_url), "%s", au ? au : app->rt->base_url_buf);
    job->api_key = (ak && ak[0] != '\0') ? strdup(ak) : nullptr;
    job->excerpt = excerpt;

    if (app->title_cancel_init) fly_cancel_reset(&app->title_cancel);
    snprintf(app->title_requested_sid, sizeof(app->title_requested_sid), "%s", app->rt->session.id);
    if (pthread_create(&app->title_worker, nullptr, title_worker_main, job) == 0) {
        app->title_worker_active = true;
        return true;
    }
    title_job_free(job);
    return false;
}

static void caret_reset(gui_app_t *app);
static bool str_contains_ci(const char *hay, const char *needle);
static bool persist_config_toml(const fly_runtime_t *rt, const char *prov, const char *model, const char *base_url);
static const char *theme_mode_name(int mode);
static const char *style_vibe_name(int vibe);
static char g_theme_save_str[16];
static char g_syntax_save_str[32];
static char g_style_save_str[16];

typedef struct save_as_job {
    ui_ev_queue_t *evq;
    char          *data;
    size_t         len;
    char           ext[16];
} save_as_job_t;

static void csv_append_field(fly_buf_t *out, const char *s) {
    if (!s) s = "";
    bool need_q = false;
    for (const char *p = s; *p; p++) {
        if (*p == ',' || *p == '"' || *p == '\n' || *p == '\r') { need_q = true; break; }
    }
    if (!need_q) { (void)fly_buf_append_cstr(out, s); return; }
    (void)fly_buf_append(out, "\"", 1);
    for (const char *p = s; *p; p++) {
        if (*p == '"') (void)fly_buf_append(out, "\"\"", 2);
        else (void)fly_buf_append(out, p, 1);
    }
    (void)fly_buf_append(out, "\"", 1);
}

static const char *detect_save_ext(const fly_ui_block_t *blk) {
    if (!blk) return "txt";
    switch (blk->kind) {
        case FLY_BLK_SVG:    return "svg";
        case FLY_BLK_CHART:  return "svg";
        case FLY_BLK_TABLE:  return "csv";
        case FLY_BLK_DIFF:   return "patch";
        case FLY_BLK_WIDGET: return "json";
        case FLY_BLK_CODE: {
            const char *t = blk->title;
            if (!t || !t[0]) return "txt";
            const char *dot = strrchr(t, '.');
            const char *lang = dot ? (dot + 1) : t;
            if (strcasecmp(lang, "json") == 0) return "json";
            if (strcasecmp(lang, "csv") == 0)  return "csv";
            if (strcasecmp(lang, "tsv") == 0)  return "tsv";
            if (strcasecmp(lang, "svg") == 0)  return "svg";
            if (strcasecmp(lang, "xml") == 0)  return "xml";
            if (strcasecmp(lang, "html") == 0 || strcasecmp(lang, "htm") == 0) return "html";
            if (strcasecmp(lang, "css") == 0)  return "css";
            if (strcasecmp(lang, "js") == 0 || strcasecmp(lang, "javascript") == 0) return "js";
            if (strcasecmp(lang, "ts") == 0 || strcasecmp(lang, "typescript") == 0) return "ts";
            if (strcasecmp(lang, "py") == 0 || strcasecmp(lang, "python") == 0) return "py";
            if (strcasecmp(lang, "c") == 0 || strcasecmp(lang, "h") == 0) return strcasecmp(lang, "h") == 0 ? "h" : "c";
            if (strcasecmp(lang, "cpp") == 0 || strcasecmp(lang, "cc") == 0) return "cpp";
            if (strcasecmp(lang, "rs") == 0 || strcasecmp(lang, "rust") == 0) return "rs";
            if (strcasecmp(lang, "go") == 0)   return "go";
            if (strcasecmp(lang, "sh") == 0 || strcasecmp(lang, "bash") == 0 || strcasecmp(lang, "zsh") == 0) return "sh";
            if (strcasecmp(lang, "toml") == 0) return "toml";
            if (strcasecmp(lang, "yaml") == 0 || strcasecmp(lang, "yml") == 0) return "yaml";
            if (strcasecmp(lang, "sql") == 0)  return "sql";
            if (strcasecmp(lang, "md") == 0 || strcasecmp(lang, "markdown") == 0) return "md";
            return "txt";
        }
        default: return "md";
    }
}

static bool build_block_save_bytes(const fly_ui_block_t *blk, char **out_data, size_t *out_len, const char **out_ext) {
    *out_data = nullptr;
    *out_len = 0;
    *out_ext = detect_save_ext(blk);
    if (!blk) return false;
    if (blk->kind == FLY_BLK_CHART && blk->viz_data) {
        return fly_viz_chart_to_svg((const fly_viz_chart_t *)blk->viz_data, out_data, out_len);
    }
    if (blk->kind == FLY_BLK_TABLE && blk->viz_data) {
        const fly_viz_table_t *t = (const fly_viz_table_t *)blk->viz_data;
        fly_buf_t cb;
        fly_buf_init(&cb);
        for (size_t c = 0; c < t->col_count; c++) {
            if (c > 0) (void)fly_buf_append(&cb, ",", 1);
            csv_append_field(&cb, t->headers ? t->headers[c] : "");
        }
        (void)fly_buf_append(&cb, "\n", 1);
        for (size_t r = 0; r < t->row_count; r++) {
            size_t ri = t->order ? t->order[r] : r;
            for (size_t c = 0; c < t->col_count; c++) {
                if (c > 0) (void)fly_buf_append(&cb, ",", 1);
                csv_append_field(&cb, (t->rows && t->rows[ri]) ? t->rows[ri][c] : "");
            }
            (void)fly_buf_append(&cb, "\n", 1);
        }
        *out_data = cb.data;
        *out_len = cb.len;
        return cb.data != nullptr;
    }
    if (blk->text && blk->len > 0) {
        char *copy = malloc(blk->len + 1u);
        if (!copy) return false;
        memcpy(copy, blk->text, blk->len);
        copy[blk->len] = '\0';
        *out_data = copy;
        *out_len = blk->len;
        return true;
    }
    return false;
}

static void on_block_save_picked(void *userdata, const char *const *filelist, int filter) {
    (void)filter;
    save_as_job_t *job = (save_as_job_t *)userdata;
    if (!job) return;
    if (filelist && filelist[0] && filelist[0][0]) {
        const char *path = filelist[0];
        FILE *fp = fopen(path, "wb");
        if (fp) {
            bool ok = (job->len == 0 || fwrite(job->data, 1, job->len, fp) == job->len);
            if (fclose(fp) != 0) ok = false;
            if (ok) ui_ev_push(job->evq, UI_EV_SAVE_DONE, job->ext, path, false);
            else ui_ev_push(job->evq, UI_EV_SAVE_DONE, job->ext, "Write failed", true);
        } else {
            ui_ev_push(job->evq, UI_EV_SAVE_DONE, job->ext, "Could not open file for writing", true);
        }
    }
    free(job->data);
    free(job);
}

static void trigger_block_save_as(gui_app_t *app, const fly_ui_block_t *blk) {
    if (!app || !blk) return;
    char *data = nullptr;
    size_t len = 0;
    const char *ext = "txt";
    if (!build_block_save_bytes(blk, &data, &len, &ext)) {
        snprintf(app->status_msg, sizeof(app->status_msg), "Nothing to save");
        return;
    }
    save_as_job_t *job = calloc(1, sizeof(*job));
    if (!job) { free(data); return; }
    job->evq = &app->evq;
    job->data = data;
    job->len = len;
    snprintf(job->ext, sizeof(job->ext), "%s", ext);

    char def_name[1024];
    const char *home = getenv("HOME");
    const char *dir = (app->exp_dir_len > 0) ? app->exp_dir
                    : ((app->rt && app->rt->cwd[0] && strcmp(app->rt->cwd, "/") != 0) ? app->rt->cwd
                    : (home && home[0] ? home : "."));
    snprintf(def_name, sizeof(def_name), "%s/fly-block-%u.%s", dir, blk->id, ext);
    SDL_ShowSaveFileDialog(on_block_save_picked, job, app->window, nullptr, 0, def_name);
}

typedef enum : uint8_t {
    GIT_OP_STAGE_ALL = 0,
    GIT_OP_STAGE_FILE,
    GIT_OP_UNSTAGE_FILE,
    GIT_OP_COMMIT,
} git_op_kind_t;

typedef struct git_op_job {
    gui_app_t    *app;
    git_op_kind_t kind;
    char          cwd[1024];
    char          arg[512];
} git_op_job_t;

static void *git_op_worker_main(void *arg) {
    git_op_job_t *j = (git_op_job_t *)arg;
    char err[256] = "";
    bool ok = false;
    const char *label = "git";
    switch (j->kind) {
        case GIT_OP_STAGE_ALL:
            ok = fly_git_stage_all(j->cwd, err, sizeof(err));
            label = ok ? "Staged all changes" : (err[0] ? err : "Stage failed");
            break;
        case GIT_OP_STAGE_FILE:
            ok = fly_git_stage_file(j->cwd, j->arg, err, sizeof(err));
            label = ok ? "Staged file" : (err[0] ? err : "Stage failed");
            break;
        case GIT_OP_UNSTAGE_FILE:
            ok = fly_git_unstage_file(j->cwd, j->arg, err, sizeof(err));
            label = ok ? "Unstaged file" : (err[0] ? err : "Unstage failed");
            break;
        case GIT_OP_COMMIT:
            ok = fly_git_commit(j->cwd, j->arg, err, sizeof(err));
            label = ok ? "Committed changes" : (err[0] ? err : "Commit failed");
            break;
    }
    ui_ev_push(&j->app->evq, UI_EV_GIT_OP_DONE, ok ? "ok" : "err", label, !ok);
    free(j);
    return nullptr;
}

static void start_git_op(gui_app_t *app, git_op_kind_t kind, const char *arg) {
    if (!app || app->git_op_active) return;
    git_op_job_t *j = calloc(1, sizeof(*j));
    if (!j) return;
    j->app = app;
    j->kind = kind;
    snprintf(j->cwd, sizeof(j->cwd), "%s", app->rt ? app->rt->cwd : "");
    if (arg) snprintf(j->arg, sizeof(j->arg), "%s", arg);
    snprintf(app->status_msg, sizeof(app->status_msg), "Running git...");
    if (pthread_create(&app->git_op_worker, nullptr, git_op_worker_main, j) == 0) {
        app->git_op_active = true;
    } else {
        free(j);
        snprintf(app->status_msg, sizeof(app->status_msg), "Failed to spawn git worker");
    }
}

static void refresh_workspaces(gui_app_t *app) {
    free(app->workspaces);
    app->workspaces = nullptr;
    app->workspace_count = 0;
    if (app->rt && app->rt->store) (void)fly_store_workspace_list(app->rt->store, &app->workspaces, &app->workspace_count);
}

static void refresh_sessions(gui_app_t *app) {
    free(app->sessions);
    app->sessions = nullptr;
    app->session_count = 0;
    /* shortcut: names are searched in the newest 500 sessions, text in all; search names in SQL if that is too few. */
    if (app->rt && app->rt->store) (void)fly_store_session_list_page(app->rt->store, 500, 0, &app->sessions, &app->session_count);
    refresh_workspaces(app);
    if (app->undo.kind != UNDO_DELETE_SESSION) return;
    for (size_t i = 0; i < app->session_count; i++) {
        if (strcmp(app->sessions[i].id, app->undo.sid) != 0) continue;
        memmove(&app->sessions[i], &app->sessions[i + 1], (app->session_count - i - 1u) * sizeof(app->sessions[0]));
        app->session_count--;
        break;
    }
}

static void free_models_list(gui_app_t *app) {
    if (!app || !app->models_list) return;
    for (size_t i = 0; i < app->models_count; i++) free(app->models_list[i]);
    free(app->models_list);
    app->models_list = nullptr;
    app->models_count = 0;
}


int collect_model_pick_items(const gui_app_t *app, model_pick_item_t *out, int max_items) {
    int n = 0;
    const char *q = app->models_filter;
    for (size_t i = 0; i < app->rt->profile_count && n < max_items; i++) {
        const fly_provider_profile_t *pp = &app->rt->profiles[i];
        if (q[0] && !str_contains_ci(pp->name, q) && !str_contains_ci(pp->model, q) && !str_contains_ci(pp->api, q)) {
            continue;
        }
        out[n].is_profile = true;
        snprintf(out[n].label, sizeof(out[n].label), "%s  (%s)", pp->name, pp->model[0] ? pp->model : pp->api);
        snprintf(out[n].hint, sizeof(out[n].hint),
                 strcmp(app->rt->active_profile, pp->name) == 0 ? "active" : "profile");
        snprintf(out[n].target, sizeof(out[n].target), "%s", pp->name);
        n++;
    }
    for (size_t i = 0; i < app->models_count && n < max_items; i++) {
        const char *mid = app->models_list[i];
        if (!mid || !mid[0]) continue;
        if (q[0] && !str_contains_ci(mid, q)) continue;
        out[n].is_profile = false;
        snprintf(out[n].label, sizeof(out[n].label), "%s", mid);
        snprintf(out[n].hint, sizeof(out[n].hint),
                 strcmp(app->rt->model_buf, mid) == 0 ? "active" : "model");
        snprintf(out[n].target, sizeof(out[n].target), "%s", mid);
        n++;
    }
    return n;
}

static void apply_model_pick_item(gui_app_t *app, const model_pick_item_t *it) {
    if (!it) return;
    if (it->is_profile) {
        if (fly_runtime_profile_use(app->rt, it->target) == FLY_OK) {
            snprintf(g_theme_save_str, sizeof(g_theme_save_str), "%s", theme_mode_name(app->theme_mode));
            snprintf(g_style_save_str, sizeof(g_style_save_str), "%s", style_vibe_name(app->style_vibe));
            (void)persist_config_toml(app->rt, app->rt->provider_buf, app->rt->model_buf, app->rt->base_url_buf);
            snprintf(app->status_msg, sizeof(app->status_msg), "Provider: %s", it->target);
        }
    } else {
        (void)fly_runtime_set_model(app->rt, nullptr, it->target);
        if (app->rt->active_profile[0]) {
            (void)fly_runtime_profile_upsert(app->rt, app->rt->active_profile,
                                             app->rt->provider_buf, app->rt->base_url_buf,
                                             it->target, nullptr);
        }
        snprintf(g_theme_save_str, sizeof(g_theme_save_str), "%s", theme_mode_name(app->theme_mode));
        snprintf(g_style_save_str, sizeof(g_style_save_str), "%s", style_vibe_name(app->style_vibe));
        (void)persist_config_toml(app->rt, app->rt->provider_buf, app->rt->model_buf, app->rt->base_url_buf);
        snprintf(app->status_msg, sizeof(app->status_msg), "Model: %s", it->target);
    }
    app->show_models = false;
    app->focus = FOCUS_COMPOSER;
    caret_reset(app);
}

typedef struct async_models_job {
    gui_app_t *app;
    char       provider[128];
    char       base_url[1024];
    char      *api_key;
} async_models_job_t;

static void *models_worker_main(void *arg) {
    async_models_job_t *job = (async_models_job_t *)arg;
    gui_app_t *app = job->app;
    fly_runtime_t tmp;
    memset(&tmp, 0, sizeof(tmp));
    fly_runtime_opts_t opts = {
        .mode = FLY_MODE_PRINT,
        .no_session = true,
        .no_tools = true,
        .provider = job->provider,
        .base_url = job->base_url,
        .api_key = job->api_key,
    };
    char **list = nullptr;
    size_t n = 0;
    bool ok = false;
    if (fly_runtime_init(&tmp, &opts) == FLY_OK) {
        ok = (fly_runtime_fetch_models(&tmp, &list, &n) == FLY_OK && n > 0);
        fly_runtime_destroy(&tmp);
    }
    if (app->models_mu_init) {
        pthread_mutex_lock(&app->models_mu);
        for (size_t i = 0; i < app->pending_models_count; i++) free(app->pending_models_list[i]);
        free(app->pending_models_list);
        app->pending_models_list = ok ? list : nullptr;
        app->pending_models_count = ok ? n : 0;
        if (ok) {
            snprintf(app->pending_models_msg, sizeof(app->pending_models_msg), "Loaded %zu models from %s", n, job->provider);
        } else if ((strstr(job->base_url, ":8888") != nullptr || str_contains_ci(job->base_url, "unsloth")) &&
                   (!job->api_key || !job->api_key[0])) {
            snprintf(app->pending_models_msg, sizeof(app->pending_models_msg), "Paste sk-unsloth-... API key to fetch models");
        } else {
            snprintf(app->pending_models_msg, sizeof(app->pending_models_msg), "No live /v1/models response (saved profiles ready)");
        }
        pthread_mutex_unlock(&app->models_mu);
    } else if (ok) {
        for (size_t i = 0; i < n; i++) free(list[i]);
        free(list);
    }
    free(job->api_key);
    free(job);
    ui_ev_push(&app->evq, UI_EV_MODELS_DONE, "", "", !ok);
    return nullptr;
}

int collect_cfg_model_matches(const gui_app_t *app, const char *q, char out[][256], int max_items) {
    int n = 0;
    if (!app || !app->models_list || app->models_count == 0 || max_items <= 0) return 0;
    /* Pass 1: filter by substring; if query equals an exact model already selected, show all so user can switch easily. */
    bool show_all = (!q || !q[0]);
    if (!show_all) {
        for (size_t i = 0; i < app->models_count; i++) {
            if (app->models_list[i] && strcmp(app->models_list[i], q) == 0) { show_all = true; break; }
        }
    }
    for (size_t i = 0; i < app->models_count && n < max_items; i++) {
        const char *mid = app->models_list[i];
        if (!mid || !mid[0]) continue;
        if (!show_all && !str_contains_ci(mid, q)) continue;
        snprintf(out[n++], 256, "%s", mid);
    }
    return n;
}

static bool get_reload_file_path(const char *name, char *out, size_t cap) {
    const char *home = getenv("HOME");
    if (!home || !home[0] || !name || !out || cap < 32) return false;
    int n = snprintf(out, cap, "%s/.fly/%s", home, name);
    return n > 0 && (size_t)n < cap;
}

static bool get_current_exe_path(char *out, size_t cap) {
    if (!out || cap < 16) return false;
    out[0] = '\0';
#ifdef __APPLE__
    uint32_t sz = (uint32_t)cap;
    if (_NSGetExecutablePath(out, &sz) == 0) {
        char resolved[4096];
        if (realpath(out, resolved) != nullptr) snprintf(out, cap, "%s", resolved);
        return out[0] != '\0';
    }
#elif defined(__linux__)
    ssize_t rl = readlink("/proc/self/exe", out, cap - 1);
    if (rl > 0) { out[rl] = '\0'; return true; }
#endif
    return false;
}

static void write_toml_escaped(FILE *fp, const char *key, const char *val);

static bool save_reload_state(const gui_app_t *app) {
    char path[1080], tmp[1100];
    if (!app || !get_reload_file_path("reload_state.toml", path, sizeof(path))) return false;
    const char *home = getenv("HOME");
    if (home && home[0]) {
        char dir[1024];
        snprintf(dir, sizeof(dir), "%s/.fly", home);
        (void)mkdir(dir, 0700);
    }
    snprintf(tmp, sizeof(tmp), "%s.new", path);
    FILE *fp = fopen(tmp, "wb");
    if (!fp) return false;
    write_toml_escaped(fp, "session_id", app->rt ? app->rt->session.id : "");
    write_toml_escaped(fp, "cwd", app->rt ? app->rt->cwd : "");
    fprintf(fp, "grid_2x2 = %s\n", app->grid_2x2 ? "true" : "false");
    fprintf(fp, "grid_active = %d\n", app->grid_active);
    for (int s = 0; s < 4; s++) {
        char k[32];
        snprintf(k, sizeof(k), "grid_sid_%d", s);
        write_toml_escaped(fp, k, app->grid_sids[s]);
    }
    fprintf(fp, "show_sidebar = %s\n", app->show_sidebar ? "true" : "false");
    fprintf(fp, "show_drawer = %s\n", app->show_drawer ? "true" : "false");
    fprintf(fp, "drawer_mode = %d\n", app->drawer_mode);
    fprintf(fp, "drawer_max = %s\n", app->drawer_max ? "true" : "false");
    fprintf(fp, "cfg_tab = %d\n", app->cfg_tab);
    write_toml_escaped(fp, "input_buf", app->input_buf);
    fprintf(fp, "input_caret = %zu\n", app->input_caret);
    fprintf(fp, "reloaded_ms = %lld\n", (long long)fly_now_ms());
    if (fclose(fp) != 0) { (void)remove(tmp); return false; }
    (void)chmod(tmp, 0600);
    if (rename(tmp, path) != 0) { (void)remove(tmp); return false; }
    return true;
}

static void open_session_in_ui(gui_app_t *app, const char *sid);
static void grid_refresh_slot(gui_app_t *app, int slot);
static bool any_quad_running(const gui_app_t *app);

static void open_config_modal(gui_app_t *app);

static bool restore_reload_state(gui_app_t *app) {
    char path[1080];
    if (!app || !get_reload_file_path("reload_state.toml", path, sizeof(path))) return false;
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return false;

    fly_toml_doc_t doc = { 0 };
    char err[128] = { 0 };
    fly_status_t pst = fly_toml_parse_file(&doc, path, err, sizeof(err));
    (void)remove(path); /* Consume immediately so future normal launches start fresh. */
    if (pst != FLY_OK) {
        fly_toml_destroy(&doc);
        return false;
    }

    const char *sid = fly_toml_get_str(&doc, "session_id", "");
    if (sid && sid[0]) open_session_in_ui(app, sid);
    app->grid_2x2 = fly_toml_get_bool(&doc, "grid_2x2", false);
    int ga = (int)fly_toml_get_int(&doc, "grid_active", 0);
    app->grid_active = (ga >= 0 && ga < 4) ? ga : 0;
    for (int s = 0; s < 4; s++) {
        char k[32];
        snprintf(k, sizeof(k), "grid_sid_%d", s);
        const char *gs = fly_toml_get_str(&doc, k, "");
        snprintf(app->grid_sids[s], sizeof(app->grid_sids[s]), "%s", gs ? gs : "");
        if (app->grid_2x2 && app->grid_sids[s][0]) grid_refresh_slot(app, s);
    }
    app->show_sidebar = fly_toml_get_bool(&doc, "show_sidebar", false);
    app->show_drawer  = fly_toml_get_bool(&doc, "show_drawer", false);
    app->drawer_mode  = (int)fly_toml_get_int(&doc, "drawer_mode", 0);
    app->drawer_max   = fly_toml_get_bool(&doc, "drawer_max", false);
    app->cfg_tab      = (int)fly_toml_get_int(&doc, "cfg_tab", 0);
    if (settings_open(app)) open_config_modal(app);
    const char *ib = fly_toml_get_str(&doc, "input_buf", "");
    if (ib && ib[0]) {
        snprintf(app->input_buf, sizeof(app->input_buf), "%s", ib);
        app->input_len = strlen(app->input_buf);
        size_t ic = (size_t)fly_toml_get_int(&doc, "input_caret", (int64_t)app->input_len);
        app->input_caret = (ic <= app->input_len) ? ic : app->input_len;
    }
    fly_toml_destroy(&doc);
    snprintf(app->status_msg, sizeof(app->status_msg), "Hot-reloaded cleanly");
    FLY_LOGI("reload", "restored UI state session=%.12s grid=%d drawer=%d",
             app->rt ? app->rt->session.id : "", app->grid_2x2 ? 1 : 0, app->show_drawer ? 1 : 0);
    return true;
}

typedef struct async_reload_job {
    gui_app_t *app;
    char       exe_path[4096];
    char       log_path[1080];
} async_reload_job_t;

static void *reload_worker_main(void *arg) {
    async_reload_job_t *job = (async_reload_job_t *)arg;
    gui_app_t *app = job->app;
    uint64_t t0 = fly_monotonic_ms();
    fly_rebuild_opts_t ro = {
        .exe_path = job->exe_path[0] ? job->exe_path : nullptr,
        .out_path = job->exe_path[0] ? job->exe_path : nullptr,
        .log_path = job->log_path[0] ? job->log_path : nullptr,
        .run_self_test = true,
    };
    FLY_LOGI("reload", "rebuilding %s (with --gui-self-test)", job->exe_path[0] ? job->exe_path : "default");
    fly_status_t st = fly_rebuild_run(&ro);
    uint32_t ms = (uint32_t)(fly_monotonic_ms() - t0);

    char msg[1600] = { 0 };
    if (st == FLY_OK) {
        snprintf(msg, sizeof(msg), "Rebuilt & verified in %.1fs", (double)ms / 1000.0);
        FLY_LOGI("reload", "%s", msg);
    } else {
        /* Read tail of reload.log so compiler/test errors surface straight in the stream. */
        FILE *lf = job->log_path[0] ? fopen(job->log_path, "rb") : nullptr;
        if (lf) {
            if (fseek(lf, 0, SEEK_END) == 0) {
                long sz = ftell(lf);
                long off = (sz > 1200) ? (sz - 1200) : 0;
                (void)fseek(lf, off, SEEK_SET);
                size_t got = fread(msg, 1, sizeof(msg) - 1, lf);
                msg[got] = '\0';
            }
            fclose(lf);
        }
        if (!msg[0]) snprintf(msg, sizeof(msg), "Rebuild failed (%s) — previous build still running", fly_status_str(st));
        FLY_LOGE("reload", "failed after %.1fs: %s", (double)ms / 1000.0, fly_status_str(st));
    }
    free(job);
    ui_ev_push(&app->evq, UI_EV_RELOAD_DONE, st == FLY_OK ? "ok" : "err", msg, st != FLY_OK);
    return nullptr;
}

typedef struct async_hot_job {
    gui_app_t *app;
    char       sym[64];
    char       rel_path[512];
} async_hot_job_t;

static void *hot_mod_worker_main(void *arg) {
    async_hot_job_t *job = (async_hot_job_t *)arg;
    gui_app_t *app = job->app;
    fly_hot_mod_result_t *res = calloc(1, sizeof(*res));
    fly_status_t st = res ? fly_hot_reload_compile_load(nullptr, job->sym, job->rel_path, res) : FLY_ERR_NO_MEMORY;
    app->pending_hot_result = res;
    char msg[1200] = { 0 };
    if (res && res->err[0]) snprintf(msg, sizeof(msg), "%s", res->err);
    else if (st == FLY_OK && res) snprintf(msg, sizeof(msg), "%s (gen %u, %ums)", res->mod_name, res->generation, res->elapsed_ms);
    else snprintf(msg, sizeof(msg), "%s", fly_status_str(st));
    char sym_copy[64];
    snprintf(sym_copy, sizeof(sym_copy), "%s", job->sym);
    free(job);
    ui_ev_push(&app->evq, UI_EV_HOT_MOD_DONE, sym_copy, msg, st != FLY_OK);
    return nullptr;
}

static void start_hot_mod_reload(gui_app_t *app, const char *sym, const char *rel_path) {
    if (!app || app->hot_mod_running || !sym || !sym[0] || !rel_path || !rel_path[0]) return;
    if (!fly_hot_reload_supported()) {
        snprintf(app->status_msg, sizeof(app->status_msg), "Hot reload unavailable — use /reload");
        return;
    }
    async_hot_job_t *job = calloc(1, sizeof(*job));
    if (!job) return;
    job->app = app;
    snprintf(job->sym, sizeof(job->sym), "%s", sym);
    snprintf(job->rel_path, sizeof(job->rel_path), "%s", rel_path);
    app->hot_mod_running = true;
    snprintf(app->status_msg, sizeof(app->status_msg), "Hot-reloading %s...", sym);
    FLY_LOGI("hot", "compiling %s (%s)", sym, rel_path);
    if (pthread_create(&app->hot_mod_worker, nullptr, hot_mod_worker_main, job) == 0) {
        app->hot_mod_worker_active = true;
    } else {
        free(job);
        app->hot_mod_running = false;
        snprintf(app->status_msg, sizeof(app->status_msg), "Failed to spawn hot-reload worker");
    }
}

static void derive_sym_from_path(const char *path, char *out, size_t cap) {
    if (!path || !out || cap < 2) return;
    const char *base = strrchr(path, '/');
    base = base ? (base + 1) : path;
    size_t i = 0;
    while (base[i] && base[i] != '.' && i + 1 < cap) {
        char c = base[i];
        out[i] = ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_') ? c : '_';
        i++;
    }
    out[i] = '\0';
}

static void start_hot_reload(gui_app_t *app) {
    if (!app || app->reload_running) return;
    async_reload_job_t *job = calloc(1, sizeof(*job));
    if (!job) return;
    job->app = app;
    (void)get_current_exe_path(job->exe_path, sizeof(job->exe_path));
    (void)get_reload_file_path("reload.log", job->log_path, sizeof(job->log_path));
    app->reload_running = true;
    app->reload_when_idle = false;
    snprintf(app->status_msg, sizeof(app->status_msg), "Rebuilding fly...");
    if (pthread_create(&app->reload_worker, nullptr, reload_worker_main, job) == 0) {
        app->reload_worker_active = true;
    } else {
        free(job);
        app->reload_running = false;
        snprintf(app->status_msg, sizeof(app->status_msg), "Failed to spawn reload worker");
    }
}

static void start_models_fetch(gui_app_t *app, const char *provider, const char *base_url, const char *api_key) {
    if (!app || app->models_loading) return;
    async_models_job_t *job = calloc(1, sizeof(*job));
    if (!job) return;
    job->app = app;
    snprintf(job->provider, sizeof(job->provider), "%s", provider ? provider : "");
    snprintf(job->base_url, sizeof(job->base_url), "%s", base_url ? base_url : "");
    job->api_key = (api_key && api_key[0]) ? strdup(api_key) : nullptr;
    snprintf(app->models_fetch_key, sizeof(app->models_fetch_key), "%s|%s", job->provider, job->base_url);
    app->models_loading = true;
    snprintf(app->models_msg, sizeof(app->models_msg), "Fetching /v1/models...");
    if (pthread_create(&app->models_worker, nullptr, models_worker_main, job) == 0) {
        app->models_worker_active = true;
    } else {
        free(job->api_key);
        free(job);
        app->models_loading = false;
        snprintf(app->models_msg, sizeof(app->models_msg), "Failed to spawn model fetch worker");
    }
}

typedef struct async_model_test_job {
    gui_app_t *app;
    char       provider[64];
    char       model[256];
    char       base_url[512];
    char      *api_key;
} async_model_test_job_t;

static void *model_test_worker_main(void *arg) {
    async_model_test_job_t *job = (async_model_test_job_t *)arg;
    gui_app_t *app = job->app;
    uint32_t lat = 0;
    char detail[200] = { 0 };
    fly_status_t st = fly_runtime_probe_model(job->provider, job->model, job->base_url, job->api_key,
                                              &lat, detail, sizeof(detail));
    char msg[256];
    if (st == FLY_OK) {
        snprintf(msg, sizeof(msg), "OK · %ums — \"%.140s\"", lat, detail);
    } else {
        snprintf(msg, sizeof(msg), "Failed · %ums — %.180s", lat, detail[0] ? detail : fly_status_str(st));
    }
    free(job->api_key);
    free(job);
    ui_ev_push(&app->evq, UI_EV_MODEL_TEST_DONE, st == FLY_OK ? "ok" : "err", msg, st != FLY_OK);
    return nullptr;
}

static void start_cfg_model_test(gui_app_t *app) {
    if (!app || app->model_test_running) return;
    static const char *const k_provs[3] = { "anthropic", "openai-completions", "openai-responses" };
    const char *prov = k_provs[app->cfg_provider_idx % 3];
    char *stored_key = nullptr;
    const char *key = nullptr;
    if (app->cfg_key_len > 0) {
        key = app->cfg_key;
    } else if (app->cfg_name_len > 0 && app->rt->store &&
               fly_store_auth_get(app->rt->store, app->cfg_name, &stored_key) == FLY_OK && stored_key && stored_key[0]) {
        key = stored_key;
    } else if (app->rt->api_key && app->rt->api_key[0]) {
        key = app->rt->api_key;
    }
    async_model_test_job_t *job = calloc(1, sizeof(*job));
    if (!job) { free(stored_key); return; }
    job->app = app;
    snprintf(job->provider, sizeof(job->provider), "%s", prov);
    snprintf(job->model, sizeof(job->model), "%s", app->cfg_model);
    snprintf(job->base_url, sizeof(job->base_url), "%s", app->cfg_url);
    job->api_key = (key && key[0]) ? strdup(key) : nullptr;
    free(stored_key);

    app->cfg_tab = 0;
    app->model_test_running = true;
    app->model_test_ok = false;
    snprintf(app->model_tested, sizeof(app->model_tested), "%s|%s", app->cfg_model, app->cfg_url);
    snprintf(app->model_test_msg, sizeof(app->model_test_msg), "Testing %s...", app->cfg_model);
    if (pthread_create(&app->model_test_worker, nullptr, model_test_worker_main, job) == 0) {
        app->model_test_active = true;
    } else {
        free(job->api_key);
        free(job);
        app->model_test_running = false;
        snprintf(app->model_test_msg, sizeof(app->model_test_msg), "Failed to spawn test worker");
    }
}

static void start_cfg_models_fetch(gui_app_t *app) {
    static const char *const k_provs[3] = { "anthropic", "openai-completions", "openai-responses" };
    const char *prov = k_provs[app->cfg_provider_idx % 3];
    char *stored_key = nullptr;
    const char *key = nullptr;
    if (app->cfg_key_len > 0) {
        key = app->cfg_key;
    } else if (app->cfg_name_len > 0 && app->rt->store &&
               fly_store_auth_get(app->rt->store, app->cfg_name, &stored_key) == FLY_OK && stored_key && stored_key[0]) {
        key = stored_key;
    } else if (app->rt->api_key && app->rt->api_key[0]) {
        key = app->rt->api_key;
    }
    start_models_fetch(app, prov, app->cfg_url, key);
    free(stored_key);
}

static void open_models_overlay(gui_app_t *app, bool fetch_live) {
    app->show_models = true;
    app->show_palette = false;
    app->show_export = false;
    app->models_sel = 0;
    app->models_filter[0] = '\0';
    app->models_filter_len = 0;
    app->models_filter_caret = 0;
    app->focus = FOCUS_MODELS;
    caret_reset(app);
    char cur_key[1200];
    snprintf(cur_key, sizeof(cur_key), "%s|%s", app->rt->provider_buf, app->rt->base_url_buf);
    if (fetch_live || app->models_count == 0 || strcmp(app->models_fetch_key, cur_key) != 0) {
        start_models_fetch(app, app->rt->provider_buf, app->rt->base_url_buf, app->rt->api_key);
    }
}

typedef struct async_changes_job {
    gui_app_t *app;
    char       cwd[1024];
} async_changes_job_t;

static void *changes_worker_main(void *arg) {
    async_changes_job_t *job = (async_changes_job_t *)arg;
    gui_app_t *app = job->app;
    fly_git_changes_t snap;
    fly_git_load_changes(job->cwd, &snap);
    if (app->changes_mu_init) {
        pthread_mutex_lock(&app->changes_mu);
        fly_git_changes_free(&app->pending_git_changes);
        app->pending_git_changes = snap;
        pthread_mutex_unlock(&app->changes_mu);
    } else {
        fly_git_changes_free(&snap);
    }
    free(job);
    ui_ev_push(&app->evq, UI_EV_CHANGES_DONE, "", "", false);
    return nullptr;
}

static void refresh_workspace_changes(gui_app_t *app) {
    if (!app || app->changes_loading) return;
    async_changes_job_t *job = calloc(1, sizeof(*job));
    if (!job) return;
    job->app = app;
    snprintf(job->cwd, sizeof(job->cwd), "%s", app->rt ? app->rt->cwd : "");
    app->changes_loading = true;
    snprintf(app->changes_msg, sizeof(app->changes_msg), "Refreshing git diff...");
    if (pthread_create(&app->changes_worker, nullptr, changes_worker_main, job) == 0) {
        app->changes_worker_active = true;
    } else {
        free(job);
        app->changes_loading = false;
        snprintf(app->changes_msg, sizeof(app->changes_msg), "Failed to start git diff worker");
    }
}

static void undo_drop_file_offer(gui_app_t *app);

static void palette_open(gui_app_t *app, const char *prefill);

static bool prompt_queue_push(gui_app_t *app, const char *text) {
    if (!app || !text || !text[0] || app->prompt_queue_len >= 16) return false;
    app->prompt_queue[app->prompt_queue_len++] = strdup(text);
    return true;
}

static char *prompt_queue_pop(gui_app_t *app) {
    if (!app || app->prompt_queue_len == 0) return nullptr;
    char *first = app->prompt_queue[0];
    if (app->prompt_queue_len > 1) {
        memmove(&app->prompt_queue[0], &app->prompt_queue[1],
                (app->prompt_queue_len - 1u) * sizeof(char *));
    }
    app->prompt_queue_len--;
    return first;
}

typedef struct bg_cb_ctx {
    gui_app_t  *app;
    const char *sid;
} bg_cb_ctx_t;

static void bg_agent_event_cb(const fly_agent_event_t *ev, void *ctx) {
    bg_cb_ctx_t *bc = (bg_cb_ctx_t *)ctx;
    gui_app_t *app = bc->app;
    const char *sid = bc->sid;
    switch (ev->kind) {
        case FLY_AGENT_EV_MESSAGE_UPDATE:
            if (ev->assistant_event != nullptr) {
                const fly_assistant_event_t *ae = ev->assistant_event;
                if (ae->kind == FLY_AEV_TEXT_DELTA && ae->delta != nullptr) {
                    ui_ev_push_id_sid(&app->evq, UI_EV_TEXT_DELTA, nullptr, nullptr, sid, ae->delta, false);
                } else if (ae->kind == FLY_AEV_THINKING_DELTA && ae->delta != nullptr) {
                    ui_ev_push_id_sid(&app->evq, UI_EV_THINKING_DELTA, nullptr, nullptr, sid, ae->delta, false);
                } else if (ae->kind == FLY_AEV_ERROR && ae->delta != nullptr) {
                    ui_ev_push_id_sid(&app->evq, UI_EV_ERROR, "Provider Error", nullptr, sid, ae->delta, true);
                }
            }
            break;
        case FLY_AGENT_EV_TOOL_EXEC_START:
            ui_ev_push_id_sid(&app->evq, UI_EV_TOOL_START, ev->tool_name ? ev->tool_name : "tool", ev->tool_call_id, sid, ev->args_json, false);
            break;
        case FLY_AGENT_EV_TOOL_EXEC_UPDATE: {
            const char *body = nullptr;
            if (ev->result && ev->result->content_len > 0 && ev->result->content[0].kind == FLY_CONTENT_TEXT) {
                body = ev->result->content[0].as.text.text;
            }
            if (body) ui_ev_push_id_sid(&app->evq, UI_EV_TOOL_UPDATE, ev->tool_name ? ev->tool_name : "tool", ev->tool_call_id, sid, body, false);
            break;
        }
        case FLY_AGENT_EV_TOOL_EXEC_END: {
            const char *body = nullptr;
            if (ev->result && ev->result->content_len > 0 && ev->result->content[0].kind == FLY_CONTENT_TEXT) {
                body = ev->result->content[0].as.text.text;
            }
            ui_ev_push_id_sid(&app->evq, UI_EV_TOOL_END, ev->tool_name ? ev->tool_name : "tool", ev->tool_call_id, sid, body, ev->is_error);
            break;
        }
        default:
            break;
    }
}

typedef struct bg_job_arg {
    gui_app_t *app;
    int        idx;
} bg_job_arg_t;

static void *bg_worker_thread_main(void *arg) {
    bg_job_arg_t *ja = (bg_job_arg_t *)arg;
    gui_app_t *app = ja->app;
    int idx = ja->idx;
    free(ja);

    char sid[64];
    snprintf(sid, sizeof(sid), "%s", app->bg[idx].session_id);
    fly_runtime_t brt;
    memset(&brt, 0, sizeof(brt));
    fly_runtime_opts_t opts = {
        .mode = FLY_MODE_PRINT,
        .db_path = app->bg[idx].db_path[0] ? app->bg[idx].db_path : nullptr,
        .cwd = app->bg[idx].cwd[0] ? app->bg[idx].cwd : nullptr,
        .session_id = sid,
        .provider = app->bg[idx].provider,
        .model_id = app->bg[idx].model_id,
        .base_url = app->bg[idx].base_url,
        .api_key = app->bg[idx].api_key,
    };
    fly_status_t st = fly_runtime_init(&brt, &opts);
    if (st != FLY_OK) {
        for (size_t i = 0; i < app->bg[idx].img_count; i++) {
            free(app->bg[idx].imgs[i].mime_type);
            free(app->bg[idx].imgs[i].data_base64);
            app->bg[idx].imgs[i].mime_type = nullptr;
            app->bg[idx].imgs[i].data_base64 = nullptr;
        }
        app->bg[idx].img_count = 0;
        ui_ev_push_id_sid(&app->evq, UI_EV_RUN_DONE, nullptr, nullptr, sid, "Failed to init session runtime", true);
        return nullptr;
    }
    brt.tool_mode = app->bg[idx].tool_mode;
    brt.approve_tool_fn = gui_approve_tool_cb;
    brt.tool_allowed_fn = gui_tool_allowed_cb;
    brt.approve_tool_ctx = &app->approval_ctx[app->bg[idx].slot + 1];
    if (app->bg[idx].mu_init) {
        pthread_mutex_lock(&app->bg[idx].mu);
        app->bg[idx].live_rt = &brt;
        if (app->bg[idx].abort_req) fly_agent_abort(&brt.agent);
        pthread_mutex_unlock(&app->bg[idx].mu);
    }
    bg_cb_ctx_t cb_ctx = { .app = app, .sid = sid };
    fly_runtime_set_event_hook(&brt, bg_agent_event_cb, &cb_ctx);
    st = fly_runtime_run_prompt_with_images(&brt, app->bg[idx].prompt ? app->bg[idx].prompt : "",
                                            app->bg[idx].imgs, app->bg[idx].img_count);
    fly_runtime_set_event_hook(&brt, nullptr, nullptr);
    if (app->bg[idx].mu_init) {
        pthread_mutex_lock(&app->bg[idx].mu);
        app->bg[idx].live_rt = nullptr;
        pthread_mutex_unlock(&app->bg[idx].mu);
    }
    for (size_t i = 0; i < app->bg[idx].img_count; i++) {
        free(app->bg[idx].imgs[i].mime_type);
        free(app->bg[idx].imgs[i].data_base64);
        app->bg[idx].imgs[i].mime_type = nullptr;
        app->bg[idx].imgs[i].data_base64 = nullptr;
    }
    app->bg[idx].img_count = 0;
    char err_buf[512] = "";
    if (st != FLY_OK) {
        snprintf(err_buf, sizeof(err_buf), "%s", brt.agent.error_message ? brt.agent.error_message : fly_status_str(st));
    }
    fly_runtime_destroy(&brt);
    ui_ev_push_id_sid(&app->evq, UI_EV_RUN_DONE, nullptr, nullptr, sid, err_buf[0] ? err_buf : nullptr, st != FLY_OK);
    return nullptr;
}

static void launch_single_prompt(gui_app_t *app, const char *raw) {
    if (!app || !raw || !raw[0] || !app->rt) return;
    if (app->remote_conn != nullptr) {
        if (app->is_streaming) {
            snprintf(app->status_msg, sizeof(app->status_msg), "Remote session is already working");
            return;
        }
        undo_drop_file_offer(app);
        app->main_stopped = false;
        fly_blocks_push(&app->blocks, FLY_BLK_USER, "You", raw, false);
        app->active_prose_id = 0;
        app->active_think_id = 0;
        app->stream_start_ms = fly_now_ms();
        app->stream_chars = 0;
        app->is_streaming = true;
        char err[256] = "";
        if (!fly_remote_prompt(app->remote_conn, raw, err, sizeof(err))) {
            app->is_streaming = false;
            fly_blocks_push(&app->blocks, FLY_BLK_ERROR, "Remote Error", err[0] ? err : "Failed to send remote prompt", false);
            snprintf(app->status_msg, sizeof(app->status_msg), "Remote error");
        } else {
            snprintf(app->status_msg, sizeof(app->status_msg), "Streaming from %s...", app->remote_active_name);
        }
        app->auto_scroll |= app->stream_follow;
        return;
    }
    if (bg_find_slot_by_sid(app, app->rt->session.id) >= 0) {
        snprintf(app->status_msg, sizeof(app->status_msg), "This session is already working");
        return;
    }
    int idx = -1;
    for (int i = 0; i < FLY_BG_MAX; i++) {
        if (!app->bg[i].running && !app->bg[i].active) { idx = i; break; }
    }
    if (idx < 0) {
        fly_blocks_push(&app->blocks, FLY_BLK_ERROR, "Busy", "All 4 background session slots are running. Stop one first.", false);
        return;
    }
    if (!app->bg[idx].mu_init) {
        if (pthread_mutex_init(&app->bg[idx].mu, nullptr) != 0) return;
        app->bg[idx].mu_init = true;
    }
    undo_drop_file_offer(app);
    app->main_stopped = false;
    int slot = 4 + idx;
    approval_rearm(app, slot);
    fly_blocks_push(&app->blocks, FLY_BLK_USER, "You", raw, false);
    app->active_prose_id = 0;
    app->active_think_id = 0;
    app->stream_start_ms = fly_now_ms();
    app->stream_chars = 0;

    app->bg[idx].app = app;
    app->bg[idx].slot = slot;
    app->bg[idx].abort_req = false;
    app->bg[idx].tool_mode = app->rt->tool_mode;
    app->bg[idx].prose_blk_id = 0;
    app->bg[idx].think_blk_id = 0;
    app->bg[idx].start_ms = app->stream_start_ms;
    app->bg[idx].chars = 0;
    fly_blocks_destroy(&app->bg[idx].blocks);
    snprintf(app->bg[idx].session_id, sizeof(app->bg[idx].session_id), "%s", app->rt->session.id);
    snprintf(app->bg[idx].db_path, sizeof(app->bg[idx].db_path), "%s", app->rt->db_path);
    snprintf(app->bg[idx].cwd, sizeof(app->bg[idx].cwd), "%s", app->rt->cwd);
    snprintf(app->bg[idx].provider, sizeof(app->bg[idx].provider), "%s", app->rt->provider_buf);
    snprintf(app->bg[idx].model_id, sizeof(app->bg[idx].model_id), "%s", app->rt->model_buf);
    snprintf(app->bg[idx].base_url, sizeof(app->bg[idx].base_url), "%s", app->rt->base_url_buf);
    free(app->bg[idx].api_key);
    app->bg[idx].api_key = (app->rt->api_key && app->rt->api_key[0]) ? strdup(app->rt->api_key) : nullptr;
    free(app->bg[idx].prompt);
    app->bg[idx].prompt = strdup(raw);
    app->bg[idx].img_count = app->pending_img_count;
    for (size_t i = 0; i < app->pending_img_count; i++) {
        app->bg[idx].imgs[i].mime_type = strdup(app->pending_img_mimes[i]);
        app->bg[idx].imgs[i].data_base64 = app->pending_img_b64[i];
        app->pending_img_b64[i] = nullptr;
        app->pending_img_names[i][0] = '\0';
        app->pending_img_mimes[i][0] = '\0';
    }
    app->pending_img_count = 0;
    bg_job_arg_t *ja = calloc(1, sizeof(*ja));
    if (!ja) return;
    ja->app = app;
    ja->idx = idx;
    app->bg[idx].running = true;
    app->is_streaming = true;
    app->auto_scroll = true;
    snprintf(app->status_msg, sizeof(app->status_msg), "Streaming...");
    if (pthread_create(&app->bg[idx].thread, nullptr, bg_worker_thread_main, ja) == 0) {
        app->bg[idx].active = true;
    } else {
        free(ja);
        app->bg[idx].running = false;
        app->is_streaming = false;
        fly_blocks_push(&app->blocks, FLY_BLK_ERROR, "Thread Error", "Failed to spawn agent worker thread", false);
    }
}

static void clear_blocks_with_textures(gui_app_t *app);
static void load_session_blocks(gui_app_t *app, const char *session_id);
static void replay_remote_messages(gui_app_t *app, const fly_remote_msg_t *msgs, size_t count);
static void start_remote_op(gui_app_t *app, int op, const fly_remote_server_t *srv, const char *arg, bool show_hidden);
static void update_window_title(gui_app_t *app);
static void input_sel_clear(gui_app_t *app);
static void caret_reset(gui_app_t *app);

static int grid_find_slot(const gui_app_t *app, const char *sid) {
    if (!app || !sid || !sid[0]) return -1;
    for (int s = 0; s < 4; s++) {
        if (app->grid_sids[s][0] && strcmp(app->grid_sids[s], sid) == 0) return s;
    }
    return -1;
}

static const char *grid_session_label(const gui_app_t *app, const char *sid, char *buf, size_t cap) {
    if (!sid || !sid[0]) { snprintf(buf, cap, "Empty"); return buf; }
    if (app->rt && strcmp(app->rt->session.id, sid) == 0 && app->rt->session.name[0]) {
        snprintf(buf, cap, "%s", app->rt->session.name);
        return buf;
    }
    for (size_t i = 0; i < app->session_count; i++) {
        if (strcmp(app->sessions[i].id, sid) == 0) {
            if (app->sessions[i].name[0]) snprintf(buf, cap, "%s", app->sessions[i].name);
            else snprintf(buf, cap, "%.12s", sid);
            return buf;
        }
    }
    snprintf(buf, cap, "%.12s", sid);
    return buf;
}

static void grid_refresh_slot(gui_app_t *app, int slot) {
    if (!app || slot < 0 || slot >= 4) return;
    fly_blocks_clear(&app->grid_blocks[slot]);
    const char *sid = app->grid_sids[slot];
    if (!sid || !sid[0] || !app->rt || !app->rt->store) return;
    fly_entry_record_t *entries = nullptr;
    size_t count = 0;
    if (fly_store_build_context_entries(app->rt->store, sid, nullptr, &entries, &count) == FLY_OK) {
        fly_blocks_load_entries(&app->grid_blocks[slot], entries, count);
        fly_entry_record_array_free(entries, count);
    }
}

static bool any_quad_running(const gui_app_t *app) {
    if (!app) return false;
    for (int s = 0; s < 4; s++) {
        if (app->qworkers[s].running) return true;
    }
    return false;
}

static bool session_is_quad_running(const gui_app_t *app, const char *sid) {
    if (!app || !sid || !sid[0]) return false;
    for (int s = 0; s < 4; s++) {
        if (app->qworkers[s].running && strcmp(app->qworkers[s].session_id, sid) == 0) return true;
    }
    return false;
}

typedef struct {
    gui_app_t *app;
    int        slot;
} quad_cb_ctx_t;

static void quad_stream_ev_cb(const fly_agent_event_t *ev, void *ctx) {
    quad_cb_ctx_t *qc = (quad_cb_ctx_t *)ctx;
    if (!qc || !qc->app || !ev) return;
    /* Starting a run clears the cancel token, so a Stop that came earlier has to be applied again. */
    pthread_mutex_lock(&qc->app->qworkers[qc->slot].mu);
    if (qc->app->qworkers[qc->slot].abort_req && qc->app->qworkers[qc->slot].live_rt) {
        fly_agent_abort(&qc->app->qworkers[qc->slot].live_rt->agent);
    }
    pthread_mutex_unlock(&qc->app->qworkers[qc->slot].mu);
    char sbuf[8];
    snprintf(sbuf, sizeof(sbuf), "%d", qc->slot);
    if (ev->kind == FLY_AGENT_EV_MESSAGE_UPDATE && ev->assistant_event != nullptr) {
        const fly_assistant_event_t *ae = ev->assistant_event;
        if (ae->kind == FLY_AEV_TEXT_DELTA && ae->delta != nullptr) {
            ui_ev_push(&qc->app->evq, UI_EV_QUAD_TEXT, sbuf, ae->delta, false);
        }
    } else if (ev->kind == FLY_AGENT_EV_TOOL_EXEC_START || ev->kind == FLY_AGENT_EV_TOOL_EXEC_END) {
        bool start = ev->kind == FLY_AGENT_EV_TOOL_EXEC_START;
        char nbuf[128];
        snprintf(nbuf, sizeof(nbuf), "%d%s", qc->slot, ev->tool_name ? ev->tool_name : "tool");
        const char *out = nullptr;
        if (!start && ev->result && ev->result->content_len > 0 && ev->result->content[0].kind == FLY_CONTENT_TEXT) {
            out = ev->result->content[0].as.text.text;
        }
        ui_ev_push_id(&qc->app->evq, start ? UI_EV_QUAD_TOOL_START : UI_EV_QUAD_TOOL_END, nbuf, ev->tool_call_id,
                      start ? ev->args_json : out, ev->is_error);
    }
}

typedef struct {
    gui_app_t *app;
    int        slot;
} quad_job_arg_t;

static void *quad_worker_entry(void *arg) {
    quad_job_arg_t *ja = (quad_job_arg_t *)arg;
    gui_app_t *app = ja->app;
    int s = ja->slot;
    free(ja);

    char sbuf[8];
    snprintf(sbuf, sizeof(sbuf), "%d", s);
    fly_runtime_t qrt;
    memset(&qrt, 0, sizeof(qrt));
    fly_runtime_opts_t opts = {
        .mode = FLY_MODE_PRINT,
        .db_path = app->qworkers[s].db_path[0] ? app->qworkers[s].db_path : nullptr,
        .cwd = app->qworkers[s].cwd[0] ? app->qworkers[s].cwd : nullptr,
        .session_id = app->qworkers[s].session_id,
        .provider = app->qworkers[s].provider,
        .model_id = app->qworkers[s].model_id,
        .base_url = app->qworkers[s].base_url,
        .api_key = app->qworkers[s].api_key,
    };
    if (fly_runtime_init(&qrt, &opts) != FLY_OK) {
        ui_ev_push(&app->evq, UI_EV_QUAD_DONE, sbuf, "Failed to init parallel runtime", true);
        return nullptr;
    }
    qrt.tool_mode = app->qworkers[s].tool_mode;
    qrt.approve_tool_fn = gui_approve_tool_cb;
    qrt.tool_allowed_fn = gui_tool_allowed_cb;
    qrt.approve_tool_ctx = &app->approval_ctx[s + 1];
    if (app->qworkers[s].mu_init) {
        pthread_mutex_lock(&app->qworkers[s].mu);
        app->qworkers[s].live_rt = &qrt;
        if (app->qworkers[s].abort_req) fly_agent_abort(&qrt.agent);
        pthread_mutex_unlock(&app->qworkers[s].mu);
    }
    quad_cb_ctx_t cb_ctx = { .app = app, .slot = s };
    fly_runtime_set_event_hook(&qrt, quad_stream_ev_cb, &cb_ctx);
    fly_status_t st = fly_runtime_run_prompt(&qrt, app->qworkers[s].prompt ? app->qworkers[s].prompt : "");
    fly_runtime_set_event_hook(&qrt, nullptr, nullptr);
    if (app->qworkers[s].mu_init) {
        pthread_mutex_lock(&app->qworkers[s].mu);
        app->qworkers[s].live_rt = nullptr;
        pthread_mutex_unlock(&app->qworkers[s].mu);
    }
    fly_runtime_destroy(&qrt);
    ui_ev_push(&app->evq, UI_EV_QUAD_DONE, sbuf, st == FLY_OK ? nullptr : fly_status_str(st), st != FLY_OK);
    return nullptr;
}

static bool launch_quad_worker(gui_app_t *app, int s, const char *prompt) {
    if (!app || s < 0 || s >= 4 || !prompt || !prompt[0]) return false;
    if (app->qworkers[s].running) return false;
    if (!app->grid_sids[s][0]) {
        fly_session_record_t ns = {};
        if (app->rt->store && fly_store_session_create(app->rt->store, app->rt->cwd, nullptr, nullptr, &ns) == FLY_OK) {
            snprintf(app->grid_sids[s], sizeof(app->grid_sids[0]), "%s", ns.id);
            refresh_sessions(app);
        } else {
            return false;
        }
    }
    if (!app->qworkers[s].mu_init) {
        if (pthread_mutex_init(&app->qworkers[s].mu, nullptr) != 0) return false;
        app->qworkers[s].mu_init = true;
    }
    approval_rearm(app, s);
    app->qworkers[s].tool_mode = app->rt->tool_mode;
    app->qworkers[s].app = app;
    app->qworkers[s].slot = s;
    app->qworkers[s].abort_req = false;
    app->qworkers[s].prose_blk_id = 0;
    snprintf(app->qworkers[s].session_id, sizeof(app->qworkers[s].session_id), "%s", app->grid_sids[s]);
    snprintf(app->qworkers[s].db_path, sizeof(app->qworkers[s].db_path), "%s", app->rt->db_path);
    snprintf(app->qworkers[s].cwd, sizeof(app->qworkers[s].cwd), "%s", app->rt->cwd);
    snprintf(app->qworkers[s].provider, sizeof(app->qworkers[s].provider), "%s", app->rt->provider_buf);
    snprintf(app->qworkers[s].model_id, sizeof(app->qworkers[s].model_id), "%s", app->rt->model_buf);
    snprintf(app->qworkers[s].base_url, sizeof(app->qworkers[s].base_url), "%s", app->rt->base_url_buf);
    free(app->qworkers[s].api_key);
    app->qworkers[s].api_key = (app->rt->api_key && app->rt->api_key[0]) ? strdup(app->rt->api_key) : nullptr;
    /* Honor each quadrant session's pinned cwd and model/provider (matching saved profile if present). */
    if (app->rt->store) {
        fly_session_record_t qrec = {};
        if (fly_store_session_get(app->rt->store, app->grid_sids[s], &qrec) == FLY_OK) {
            if (qrec.cwd[0] && strcmp(qrec.cwd, "/") != 0) {
                struct stat qst;
                if (stat(qrec.cwd, &qst) == 0 && S_ISDIR(qst.st_mode)) {
                    snprintf(app->qworkers[s].cwd, sizeof(app->qworkers[s].cwd), "%s", qrec.cwd);
                }
            }
            if (qrec.model_provider[0]) snprintf(app->qworkers[s].provider, sizeof(app->qworkers[s].provider), "%s", qrec.model_provider);
            if (qrec.model_id[0]) snprintf(app->qworkers[s].model_id, sizeof(app->qworkers[s].model_id), "%s", qrec.model_id);
            for (size_t pi = 0; pi < app->rt->profile_count; pi++) {
                const fly_provider_profile_t *pp = &app->rt->profiles[pi];
                if (strcmp(pp->api, app->qworkers[s].provider) == 0 && strcmp(pp->model, app->qworkers[s].model_id) == 0) {
                    snprintf(app->qworkers[s].base_url, sizeof(app->qworkers[s].base_url), "%s", pp->base_url);
                    char *pk = nullptr;
                    if (fly_store_auth_get(app->rt->store, pp->name, &pk) == FLY_OK && pk && pk[0]) {
                        free(app->qworkers[s].api_key);
                        app->qworkers[s].api_key = pk;
                    } else {
                        free(pk);
                    }
                    break;
                }
            }
        }
    }
    if (app->grid_use_worktrees && app->qworkers[s].cwd[0] && strcmp(app->qworkers[s].cwd, "/") != 0) {
        if (!app->grid_wt_paths[s][0]) {
            char slot_lbl[16], werr[192] = "";
            snprintf(slot_lbl, sizeof(slot_lbl), "pane-%d", s + 1);
            if (fly_worktree_create(app->qworkers[s].cwd, slot_lbl,
                                    app->grid_wt_paths[s], sizeof(app->grid_wt_paths[s]),
                                    app->grid_wt_branches[s], sizeof(app->grid_wt_branches[s]),
                                    werr, sizeof(werr)) == FLY_OK) {
                FLY_LOGI("worktree", "Slot %d isolated on %s (%s)", s + 1,
                         app->grid_wt_branches[s], app->grid_wt_paths[s]);
            } else {
                /* Never fall back to the shared folder: the user asked for isolation. */
                FLY_LOGW("worktree", "Slot %d worktree failed: %s", s + 1, werr);
                app->grid_wt_paths[s][0] = '\0';
                snprintf(app->status_msg, sizeof(app->status_msg),
                         "Pane %d not started: couldn't isolate it (%.70s)", s + 1, werr[0] ? werr : "not a git repo");
                return false;
            }
        }
        if (app->grid_wt_paths[s][0]) {
            snprintf(app->qworkers[s].cwd, sizeof(app->qworkers[s].cwd), "%s", app->grid_wt_paths[s]);
        }
    }
    free(app->qworkers[s].prompt);
    app->qworkers[s].prompt = strdup(prompt);

    if (s == app->grid_active && app->grid_blocks[s].count == 0 && app->blocks.count > 0) {
        grid_refresh_slot(app, s);
    }
    fly_blocks_push(&app->grid_blocks[s], FLY_BLK_USER, "You", prompt, false);
    if (s == app->grid_active) {
        fly_blocks_push(&app->blocks, FLY_BLK_USER, "You", prompt, false);
    }

    undo_drop_file_offer(app);
    quad_job_arg_t *ja = calloc(1, sizeof(quad_job_arg_t));
    if (!ja) return false;
    ja->app = app;
    ja->slot = s;
    app->qworkers[s].running = true;
    if (pthread_create(&app->qworkers[s].thread, nullptr, quad_worker_entry, ja) == 0) {
        app->qworkers[s].active = true;
        snprintf(app->status_msg, sizeof(app->status_msg), "Pane %d working...", s + 1);
        return true;
    }
    free(ja);
    app->qworkers[s].running = false;
    return false;
}

static void grid_toggle(gui_app_t *app) {
    if (!app) return;
    app->grid_2x2 = !app->grid_2x2;
    if (app->grid_2x2) {
        app->show_favorites = false;
        app->grid_active = 0;
        snprintf(app->grid_sids[0], sizeof(app->grid_sids[0]), "%s", app->rt->session.id);
        int next = 1;
        for (size_t i = 0; i < app->session_count && next < 4; i++) {
            if (strcmp(app->sessions[i].id, app->rt->session.id) == 0) continue;
            snprintf(app->grid_sids[next], sizeof(app->grid_sids[next]), "%s", app->sessions[i].id);
            grid_refresh_slot(app, next);
            next++;
        }
        while (next < 4) {
            app->grid_sids[next][0] = '\0';
            fly_blocks_clear(&app->grid_blocks[next]);
            next++;
        }
        snprintf(app->status_msg, sizeof(app->status_msg), "2x2 session grid");
    } else {
        snprintf(app->status_msg, sizeof(app->status_msg), "Single session view");
    }
}

static void grid_select_slot(gui_app_t *app, int slot) {
    if (!app || slot < 0 || slot >= 4) return;
    if (slot == app->grid_active) return;
    int old = app->grid_active;
    /* A running pane already has newer blocks than the database. */
    if (old >= 0 && old < 4 && app->grid_sids[old][0] && !app->qworkers[old].running) {
        grid_refresh_slot(app, old);
    }
    app->grid_active = slot;
    if (app->grid_sids[slot][0] && strcmp(app->grid_sids[slot], app->rt->session.id) != 0) {
        load_session_blocks(app, app->grid_sids[slot]);
    }
}

static void open_session_in_ui(gui_app_t *app, const char *sid) {
    if (!app || !sid || !sid[0]) return;
    if (app->grid_2x2) {
        int existing = grid_find_slot(app, sid);
        if (existing >= 0) {
            grid_select_slot(app, existing);
            return;
        }
        snprintf(app->grid_sids[app->grid_active], sizeof(app->grid_sids[0]), "%s", sid);
        load_session_blocks(app, sid);
        grid_refresh_slot(app, app->grid_active);
        return;
    }
    load_session_blocks(app, sid);
}

static void open_rename_modal(gui_app_t *app, const char *sid) {
    if (!app || !sid || !sid[0]) return;
    char cur[256] = { 0 };
    (void)grid_session_label(app, sid, cur, sizeof(cur));
    snprintf(app->rename_sid, sizeof(app->rename_sid), "%s", sid);
    snprintf(app->rename_buf, sizeof(app->rename_buf), "%s", cur);
    app->rename_len = strlen(app->rename_buf);
    app->rename_caret = app->rename_len;
    app->show_rename = true;
    app->show_sess_ctx = false;
    app->show_palette = false;
    app->focus = FOCUS_RENAME;
    input_sel_clear(app);
    caret_reset(app);
}

static void save_rename_modal(gui_app_t *app) {
    if (!app || !app->rename_sid[0]) return;
    if (app->rt && app->rt->store) {
        (void)fly_store_session_set_name(app->rt->store, app->rename_sid, app->rename_buf);
        if (strcmp(app->rt->session.id, app->rename_sid) == 0) {
            snprintf(app->rt->session.name, sizeof(app->rt->session.name), "%s", app->rename_buf);
        }
    }
    refresh_sessions(app);
    update_window_title(app);
    app->show_rename = false;
    app->focus = FOCUS_COMPOSER;
    input_sel_clear(app);
    caret_reset(app);
    snprintf(app->status_msg, sizeof(app->status_msg), "Renamed session");
}

/* The toast is gone: make a pending delete real and drop anything kept for undo. */
static void undo_commit(gui_app_t *app) {
    if (app->undo.kind == UNDO_DELETE_SESSION && app->rt && app->rt->store) {
        (void)fly_store_session_delete(app->rt->store, app->undo.sid);
    }
    free(app->undo.diff);
    memset(&app->undo, 0, sizeof(app->undo));
}

/* Undoing file changes after an agent has run again would also throw away its new edits. */
static void undo_drop_file_offer(gui_app_t *app) {
    if (app->undo.kind == UNDO_REWIND || app->undo.kind == UNDO_HUNK_REVERT) undo_commit(app);
}

static void undo_offer(gui_app_t *app, undo_kind_t kind, const char *msg) {
    app->undo.kind = kind;
    app->undo.until_ms = fly_monotonic_ms() + 10000u;
    snprintf(app->undo.msg, sizeof(app->undo.msg), "%s", msg);
}

static void delete_session_by_id(gui_app_t *app, const char *sid) {
    if (!app || !sid || !sid[0]) return;
    if (bg_find_slot_by_sid(app, sid) >= 0 || session_is_quad_running(app, sid)) {
        snprintf(app->status_msg, sizeof(app->status_msg), "Stop the agent before deleting this session");
        return;
    }
    bool was_current = (strcmp(app->rt->session.id, sid) == 0);
    char label[96], msg[128];
    (void)grid_session_label(app, sid, label, sizeof(label));
    snprintf(msg, sizeof(msg), "Deleted \"%.60s\"", label);
    char gone[64];
    snprintf(gone, sizeof(gone), "%s", sid); /* sid may point into app->sessions */
    sid = gone;
    undo_commit(app);
    snprintf(app->undo.sid, sizeof(app->undo.sid), "%s", sid);
    undo_offer(app, UNDO_DELETE_SESSION, msg);
    refresh_sessions(app);
    for (int s = 0; s < 4; s++) {
        if (strcmp(app->grid_sids[s], sid) == 0) {
            app->grid_sids[s][0] = '\0';
            fly_blocks_clear(&app->grid_blocks[s]);
        }
    }
    if (was_current) {
        clear_blocks_with_textures(app);
        if (app->session_count > 0) {
            load_session_blocks(app, app->sessions[0].id);
        } else {
            (void)fly_runtime_new_session(app->rt, nullptr, nullptr);
            refresh_sessions(app);
        }
        if (app->grid_2x2 && app->grid_active >= 0 && app->grid_active < 4) {
            snprintf(app->grid_sids[app->grid_active], sizeof(app->grid_sids[0]), "%s", app->rt->session.id);
        }
        update_window_title(app);
    }
    snprintf(app->status_msg, sizeof(app->status_msg), "%s", msg);
}

static const char *blk_kind_label(fly_block_kind_t k) {
    switch (k) {
        case FLY_BLK_USER:     return "user";
        case FLY_BLK_PROSE:    return "assistant";
        case FLY_BLK_THINKING: return "thinking";
        case FLY_BLK_CODE:     return "code";
        case FLY_BLK_DIFF:     return "diff";
        case FLY_BLK_TOOL:     return "tool";
        case FLY_BLK_ERROR:    return "error";
        case FLY_BLK_CHART:    return "chart";
        case FLY_BLK_GRAPH:    return "graph";
        case FLY_BLK_TABLE:    return "table";
        case FLY_BLK_WIDGET:   return "widget";
        case FLY_BLK_IMAGE:    return "image";
        case FLY_BLK_SVG:      return "svg";
    }
    return "block";
}

static void sync_block_fav_ids(gui_app_t *app) {
    if (!app->rt) return;
    for (size_t i = 0; i < app->blocks.count; i++) {
        fly_ui_block_t *blk = &app->blocks.items[i];
        blk->fav_id = 0;
        if (!blk->text || blk->len == 0) continue;
        for (size_t f = 0; f < app->favorite_count; f++) {
            const fly_favorite_record_t *fv = &app->favorites[f];
            if (strcmp(fv->session_id, app->rt->session.id) == 0 && fv->full_text &&
                strcmp(fv->full_text, blk->text) == 0) {
                blk->fav_id = fv->id;
                break;
            }
        }
    }
}

static void refresh_favorites(gui_app_t *app) {
    fly_favorite_record_array_free(app->favorites, app->favorite_count);
    app->favorites = nullptr;
    app->favorite_count = 0;
    if (app->rt && app->rt->store) {
        (void)fly_store_fav_list(app->rt->store, 200, &app->favorites, &app->favorite_count);
    }
    sync_block_fav_ids(app);
}

static void make_fav_snippet(const char *text, size_t len, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!text || len == 0) return;
    size_t j = 0;
    bool last_ws = true;
    for (size_t i = 0; i < len && j + 4 < cap; ) {
        unsigned char c = (unsigned char)text[i];
        if (c == '\n' || c == '\r' || c == '\t' || c == ' ') {
            if (!last_ws) { out[j++] = ' '; last_ws = true; }
            i++;
            continue;
        }
        /* Copy full UTF-8 codepoint so Kannada/Devanagari sequences never split. */
        size_t cp = 1;
        if ((c & 0xE0) == 0xC0) cp = 2;
        else if ((c & 0xF0) == 0xE0) cp = 3;
        else if ((c & 0xF8) == 0xF0) cp = 4;
        if (i + cp > len || j + cp + 4 >= cap) break;
        memcpy(out + j, text + i, cp);
        j += cp;
        i += cp;
        last_ws = false;
    }
    if (j > 0 && out[j - 1] == ' ') j--;
    if (j < len && j + 3 < cap) {
        /* Append ellipsis when truncated. */
        size_t non_ws = 0;
        for (size_t k = 0; k < len; k++) if (text[k] != ' ' && text[k] != '\n') non_ws++;
        if (j < non_ws) { memcpy(out + j, "...", 3); j += 3; }
    }
    out[j] = '\0';
}

static void toggle_block_favorite(gui_app_t *app, fly_ui_block_t *blk) {
    if (!app->rt || !app->rt->store || !blk || !blk->text || blk->len == 0) return;
    if (blk->fav_id > 0) {
        (void)fly_store_fav_remove(app->rt->store, blk->fav_id);
        blk->fav_id = 0;
        refresh_favorites(app);
        snprintf(app->status_msg, sizeof(app->status_msg), "Removed favorite");
    } else {
        char snippet[280];
        make_fav_snippet(blk->text, blk->len, snippet, sizeof(snippet));
        int64_t new_id = 0;
        if (fly_store_fav_add(app->rt->store, app->rt->session.id, app->rt->session.name,
                              blk_kind_label(blk->kind), blk->title, snippet, blk->text, &new_id) == FLY_OK) {
            blk->fav_id = new_id;
            refresh_favorites(app);
            snprintf(app->status_msg, sizeof(app->status_msg), "Saved to /favorites");
        }
    }
}

static void load_session_blocks(gui_app_t *app, const char *session_id);

static void jump_to_favorite(gui_app_t *app, const fly_favorite_record_t *fv) {
    if (!fv) return;
    app->show_favorites = false;
    if (fv->session_id[0] && strcmp(fv->session_id, app->rt->session.id) != 0) {
        load_session_blocks(app, fv->session_id);
    }
    sync_block_fav_ids(app);
    uint32_t match_id = 0;
    /* Pass 1: exact text match */
    if (fv->full_text && fv->full_text[0]) {
        for (size_t i = 0; i < app->blocks.count; i++) {
            const fly_ui_block_t *b = &app->blocks.items[i];
            if (b->text && strcmp(b->text, fv->full_text) == 0) { match_id = b->id; break; }
        }
    }
    /* Pass 2: prefix/substring match (handles blocks parsed differently on reload) */
    if (match_id == 0 && fv->full_text && fv->full_text[0]) {
        char needle[64];
        size_t nl = strlen(fv->full_text);
        if (nl > 48) nl = 48;
        memcpy(needle, fv->full_text, nl);
        needle[nl] = '\0';
        for (size_t i = 0; i < app->blocks.count; i++) {
            const fly_ui_block_t *b = &app->blocks.items[i];
            if (b->text && strstr(b->text, needle) != nullptr) { match_id = b->id; break; }
        }
    }
    if (match_id != 0) {
        app->selected_block_id = match_id;
        app->scroll_to_block_id = match_id;
        app->auto_scroll = false;
        snprintf(app->status_msg, sizeof(app->status_msg), "Jumped to favorite");
    } else {
        snprintf(app->status_msg, sizeof(app->status_msg), "Opened session (block not visible)");
    }
}

/* Text search across all sessions, for "session: words" in the palette. */
static void run_fts_search(gui_app_t *app) {
    free(app->fts_hits);
    app->fts_hits = nullptr;
    app->fts_count = 0;
    if (!app->rt || !app->rt->store || strncasecmp(app->palette_buf, "session:", 8) != 0) return;
    const char *q = app->palette_buf + 8;
    while (*q == ' ') q++;
    if (!q[0]) return;
    char query[300];
    /* The last word is still being typed, so match words that start with it. */
    snprintf(query, sizeof(query), "%s%s", q, isalnum((unsigned char)q[strlen(q) - 1]) || (unsigned char)q[strlen(q) - 1] >= 0x80 ? "*" : "");
    (void)fly_store_search_fts(app->rt->store, query, 40, &app->fts_hits, &app->fts_count);
}

static void replay_remote_messages(gui_app_t *app, const fly_remote_msg_t *msgs, size_t count) {
    if (!app) return;
    clear_blocks_with_textures(app);
    for (size_t mi = 0; mi < count; mi++) {
        const fly_remote_msg_t *rm = &msgs[mi];
        if (!rm->text || !rm->text[0]) continue;
        if (strcmp(rm->role, "user") == 0) {
            fly_blocks_push(&app->blocks, FLY_BLK_USER, "You", rm->text, false);
        } else if (strcmp(rm->role, "assistant") == 0) {
            fly_blocks_append_markdown(&app->blocks, rm->text);
        } else if (strcmp(rm->role, "toolResult") == 0) {
            fly_ui_block_t *tb = fly_blocks_tool_start(&app->blocks, rm->tool_name[0] ? rm->tool_name : "tool", "", nullptr);
            if (tb) fly_block_tool_end(tb, rm->text, rm->is_error);
        }
    }
    app->auto_scroll = true;
}

static void clear_blocks_with_textures(gui_app_t *app) {
    for (size_t i = 0; i < app->blocks.count; i++) {
        fly_ui_block_t *b = &app->blocks.items[i];
        if ((b->kind == FLY_BLK_IMAGE || b->kind == FLY_BLK_SVG) && b->viz_data) {
            fly_gpu_destroy_image(&app->gpu, (SDL_GPUTexture *)b->viz_data);
            b->viz_data = nullptr;
        }
    }
    app->pinned_block_id = 0;
    app->selected_block_id = 0;
    app->copy_flash_kind = COPY_FLASH_NONE;
    app->stream_clear_at = 0;
    fly_blocks_clear(&app->blocks);
}

/* Push the viewport past existing blocks like a terminal's Ctrl+L, keeping scrollback above. */
static void clear_stream_view(gui_app_t *app) {
    app->stream_clear_at = app->blocks.count;
    app->stream_follow = true;
    app->auto_scroll = true;
    snprintf(app->status_msg, sizeof(app->status_msg), "Cleared view (scroll up for earlier messages)");
}

static void load_session_blocks(gui_app_t *app, const char *session_id) {
    if (!app->rt || !app->rt->store || !session_id) return;
    char sid[64];
    snprintf(sid, sizeof(sid), "%s", session_id);
    /* Opening a session that is waiting to be deleted (favorites, /tree) keeps it. */
    if (app->undo.kind == UNDO_DELETE_SESSION && strcmp(app->undo.sid, sid) == 0) {
        app->undo.kind = UNDO_NONE;
        refresh_sessions(app);
    }
    bg_detach_current(app);
    if (fly_runtime_switch_session(app->rt, sid) != FLY_OK) {
        (void)bg_reattach_current(app);
        refresh_sessions(app);
        snprintf(app->status_msg, sizeof(app->status_msg), "That session is no longer saved");
        return;
    }
    /* Refresh immediately so list reflects the active switch. */
    refresh_sessions(app);
    if (bg_reattach_current(app)) {
        if (app->rt->cwd[0] != '\0' && strcmp(app->rt->cwd, "/") != 0) {
            snprintf(app->launch_cwd, sizeof(app->launch_cwd), "%s", app->rt->cwd);
        }
        update_window_title(app);
        app->show_favorites = false;
        app->stream_scroll_y = 0.0f;
        app->auto_scroll = true;
        snprintf(app->status_msg, sizeof(app->status_msg), "Streaming...");
        return;
    }
    clear_blocks_with_textures(app);
    fly_entry_record_t *entries = nullptr;
    size_t count = 0;
    if (fly_store_build_context_entries(app->rt->store, sid, nullptr, &entries, &count) == FLY_OK) {
        fly_blocks_load_entries(&app->blocks, entries, count);
        fly_entry_record_array_free(entries, count);
    }
    sync_block_fav_ids(app);
    if (app->rt->cwd[0] != '\0' && strcmp(app->rt->cwd, "/") != 0) {
        snprintf(app->launch_cwd, sizeof(app->launch_cwd), "%s", app->rt->cwd);
    }
    update_window_title(app);
    app->show_favorites = false;
    app->stream_scroll_y = 0.0f;
    app->auto_scroll = true;
    if (app->rt->session.name[0] != '\0') {
        snprintf(app->status_msg, sizeof(app->status_msg), "Opened: %.64s", app->rt->session.name);
    } else {
        snprintf(app->status_msg, sizeof(app->status_msg), "Opened session %.12s", sid);
    }
}

static void persist_widget_entry(gui_app_t *app, const fly_widget_tree_t *wt) {
    if (!app->rt || !app->rt->store || !wt || !wt->raw_json) return;
    fly_entry_record_t e = {};
    snprintf(e.session_id, sizeof(e.session_id), "%s", app->rt->session.id);
    snprintf(e.parent_id, sizeof(e.parent_id), "%s", app->rt->last_entry_id);
    e.kind = FLY_ENTRY_CUSTOM;
    e.custom_type = strdup("fly-ui");
    e.text_body = strdup(wt->title);
    e.payload = strdup(wt->raw_json);
    if (fly_store_entry_append(app->rt->store, &e) == FLY_OK) {
        snprintf(app->rt->last_entry_id, sizeof(app->rt->last_entry_id), "%s", e.id);
        snprintf(app->rt->session.leaf_id, sizeof(app->rt->session.leaf_id), "%s", e.id);
    }
    fly_entry_record_free(&e);
}

static fly_status_t render_widget_tool_exec(const fly_tool_exec_ctx_t *ctx, fly_tool_result_t *out_res) {
    gui_app_t *app = (gui_app_t *)ctx->tool_ctx;
    const fly_json_t *spec = fly_json_obj_get(ctx->args, "spec");
    if (!spec) return fly_tool_result_set_text(out_res, "missing required 'spec' field", true);

    fly_buf_t json_buf;
    fly_buf_init(&json_buf);
    if (spec->kind == FLY_JSON_STRING) {
        (void)fly_buf_append(&json_buf, spec->as.string.ptr, spec->as.string.len);
    } else if (fly_json_stringify(spec, &json_buf) != FLY_OK) {
        fly_buf_free(&json_buf);
        return fly_tool_result_set_text(out_res, "failed to serialize widget spec", true);
    }

    char werr[128] = { 0 };
    fly_widget_tree_t *check = fly_widget_parse(json_buf.data, json_buf.len, werr, sizeof(werr));
    if (!check) {
        char msg[200];
        snprintf(msg, sizeof(msg), "invalid fly-ui widget spec: %s", werr);
        fly_buf_free(&json_buf);
        return fly_tool_result_set_text(out_res, msg, true);
    }
    if (app) {
        persist_widget_entry(app, check);
        ui_ev_push(&app->evq, UI_EV_WIDGET, check->title, json_buf.data, false);
    }
    fly_widget_tree_free(check);
    fly_buf_free(&json_buf);
    return fly_tool_result_set_text(out_res, "Widget rendered in fly GUI and persisted to session SQLite.", false);
}

static void persist_chart_entry(gui_app_t *app, const fly_viz_chart_t *vc) {
    if (!app->rt || !app->rt->store || !vc || !vc->raw_json) return;
    fly_entry_record_t e = {};
    snprintf(e.session_id, sizeof(e.session_id), "%s", app->rt->session.id);
    snprintf(e.parent_id, sizeof(e.parent_id), "%s", app->rt->last_entry_id);
    e.kind = FLY_ENTRY_CUSTOM;
    e.custom_type = strdup("fly-chart");
    e.text_body = strdup(vc->title);
    e.payload = strdup(vc->raw_json);
    if (fly_store_entry_append(app->rt->store, &e) == FLY_OK) {
        snprintf(app->rt->last_entry_id, sizeof(app->rt->last_entry_id), "%s", e.id);
        snprintf(app->rt->session.leaf_id, sizeof(app->rt->session.leaf_id), "%s", e.id);
    }
    fly_entry_record_free(&e);
}

static fly_status_t render_chart_tool_exec(const fly_tool_exec_ctx_t *ctx, fly_tool_result_t *out_res) {
    gui_app_t *app = (gui_app_t *)ctx->tool_ctx;
    const fly_json_t *spec = fly_json_obj_get(ctx->args, "spec");
    if (!spec) return fly_tool_result_set_text(out_res, "missing required 'spec' field", true);

    fly_buf_t json_buf;
    fly_buf_init(&json_buf);
    if (spec->kind == FLY_JSON_STRING) {
        (void)fly_buf_append(&json_buf, spec->as.string.ptr, spec->as.string.len);
    } else if (fly_json_stringify(spec, &json_buf) != FLY_OK) {
        fly_buf_free(&json_buf);
        return fly_tool_result_set_text(out_res, "failed to serialize chart spec", true);
    }

    char cerr[128] = { 0 };
    fly_viz_chart_t *check = fly_viz_chart_parse(json_buf.data, json_buf.len, cerr, sizeof(cerr));
    if (!check) {
        char msg[200];
        snprintf(msg, sizeof(msg), "invalid fly-chart spec: %s", cerr);
        fly_buf_free(&json_buf);
        return fly_tool_result_set_text(out_res, msg, true);
    }
    if (app) {
        persist_chart_entry(app, check);
        ui_ev_push(&app->evq, UI_EV_CHART, check->title, json_buf.data, false);
    }
    fly_viz_chart_free(check);
    fly_buf_free(&json_buf);
    return fly_tool_result_set_text(out_res, "Chart rendered natively in fly GUI and persisted to session SQLite.", false);
}

static void register_gui_tools(gui_app_t *app) {
    if (!app->rt) return;
    static const char *k_widget_schema =
        "{\"type\":\"object\",\"properties\":{\"spec\":{\"type\":\"object\",\"description\":\"Widget tree with 'type' (card|row|col|tabs|heading|text|badge|button|toggle|checkbox|slider|choice|sparkline), optional 'title'/'label'/'id'/'value'/'options'/'min'/'max'/'step'/'action'/'submit', and 'children' array. Example: {\\\"type\\\":\\\"card\\\",\\\"title\\\":\\\"Controls\\\",\\\"children\\\":[{\\\"type\\\":\\\"toggle\\\",\\\"id\\\":\\\"s\\\",\\\"label\\\":\\\"Stream\\\",\\\"value\\\":true}]}\"}},\"required\":[\"spec\"]}";
    static const char *k_chart_schema =
        "{\"type\":\"object\",\"properties\":{\"spec\":{\"type\":\"object\",\"description\":\"Native chart spec. Example: {\\\"type\\\":\\\"bar\\\",\\\"title\\\":\\\"Revenue\\\",\\\"unit\\\":\\\"$k\\\",\\\"labels\\\":[\\\"Q1\\\",\\\"Q2\\\"],\\\"series\\\":[{\\\"name\\\":\\\"2026\\\",\\\"values\\\":[120,180]}]}\"}},\"required\":[\"spec\"]}";
    fly_agent_tool_t rw = {
        .name = "render_widget",
        .label = "Render Widget",
        .description = "Render a safe declarative interactive widget (tabs, toggles, sliders, checkboxes, choices, sparklines, buttons) inside the fly GUI stream.",
        .parameters_json = k_widget_schema,
        .execute = render_widget_tool_exec,
        .tool_ctx = app,
    };
    fly_agent_tool_t rc = {
        .name = "render_chart",
        .label = "Render Chart",
        .description = "Render a native chart (bar, line, scatter, sparkline, flamegraph) with HarfBuzz/Indic labels and hover tooltips inside the fly GUI stream. Use when the user asks to visualize data as a chart; prefer this over raw SVG.",
        .parameters_json = k_chart_schema,
        .execute = render_chart_tool_exec,
        .tool_ctx = app,
    };
    size_t n = app->rt->agent.tools_len;
    fly_agent_tool_t *next = (fly_agent_tool_t *)calloc(n + 2, sizeof(fly_agent_tool_t));
    if (!next) return;
    if (n > 0) memcpy(next, app->rt->agent.tools, n * sizeof(fly_agent_tool_t));
    next[n] = rw;
    next[n + 1] = rc;
    (void)fly_agent_set_tools(&app->rt->agent, next, n + 2);
    free(next);
}

static void save_last_workspace_dir(const char *dir);
static void SDLCALL on_workspace_dir_picked(void *userdata, const char *const *filelist, int filter);

static bool handle_edit_key(gui_app_t *app, SDL_Keycode key, SDL_Keymod mod);
static void submit_prompt(gui_app_t *app, const char *raw);

#ifdef __APPLE__
static void on_macos_menu_action(fly_menu_action_t action, void *ctx) {
    gui_app_t *app = (gui_app_t *)ctx;
    if (!app) return;
    char act[16];
    snprintf(act, sizeof(act), "%u", (unsigned)action);
    ui_ev_push(&app->evq, UI_EV_MENU_ACTION, act, nullptr, false);
}

static void handle_menu_action(gui_app_t *app, fly_menu_action_t action) {
    switch (action) {
        case FLY_MENU_SETTINGS:         submit_prompt(app, "/config"); break;
        case FLY_MENU_NEW_SESSION:      submit_prompt(app, "/new"); break;
        case FLY_MENU_FORK_SESSION:     submit_prompt(app, "/fork"); break;
        case FLY_MENU_OPEN_WORKSPACE:   submit_prompt(app, "/cwd"); break;
        case FLY_MENU_EXPORT:           submit_prompt(app, "/export"); break;
        case FLY_MENU_CUT:              (void)handle_edit_key(app, SDLK_X, SDL_KMOD_GUI); break;
        case FLY_MENU_COPY:             (void)handle_edit_key(app, SDLK_C, SDL_KMOD_GUI); break;
        case FLY_MENU_PASTE:            (void)handle_edit_key(app, SDLK_V, SDL_KMOD_GUI); break;
        case FLY_MENU_SELECT_ALL:       (void)handle_edit_key(app, SDLK_A, SDL_KMOD_GUI); break;
        case FLY_MENU_FIND_IN_SESSION:
            app->find.open = true;
            app->focus = FOCUS_FIND;
            gui_find_scan(&app->find, &app->blocks);
            input_sel_clear(app);
            break;
        case FLY_MENU_SEARCH_SESSIONS:
            palette_open(app, "session: ");
            break;
        case FLY_MENU_CLEAR_STREAM:     submit_prompt(app, "/clear"); break;
        case FLY_MENU_COMMAND_PALETTE:
            if (app->show_palette) {
                app->show_palette = false;
                app->focus = FOCUS_COMPOSER;
                input_sel_clear(app);
            } else {
                palette_open(app, "");
            }
            break;
        case FLY_MENU_TOGGLE_SIDEBAR:   app->show_sidebar = !app->show_sidebar; break;
        case FLY_MENU_TOGGLE_DRAWER:
            app->show_drawer = !app->show_drawer;
            if (!app->show_drawer) app->drawer_max = false;
            break;
        case FLY_MENU_MAXIMIZE_DRAWER:
            if (!app->show_drawer) {
                app->show_drawer = true;
                app->drawer_max = true;
            } else {
                app->drawer_max = !app->drawer_max;
            }
            snprintf(app->status_msg, sizeof(app->status_msg),
                     app->drawer_max ? "Drawer maximized (Cmd+Option+Shift+B to restore)" : "Drawer restored");
            break;
        case FLY_MENU_CHANGES:          submit_prompt(app, "/changes"); break;
        case FLY_MENU_FAVORITES:        submit_prompt(app, "/favorites"); break;
        case FLY_MENU_TREE:             submit_prompt(app, "/tree"); break;
        case FLY_MENU_TOGGLE_SPLIT:     grid_toggle(app); break;
        case FLY_MENU_MAXIMIZE_PANE:
            if (app->grid_2x2) {
                app->grid_2x2 = false;
                snprintf(app->status_msg, sizeof(app->status_msg), "Maximized pane %d (Cmd+Shift+Enter to restore 2x2)", app->grid_active + 1);
            } else {
                app->grid_2x2 = true;
                if (!app->grid_sids[0][0] && app->rt && app->rt->session.id[0]) {
                    snprintf(app->grid_sids[0], sizeof(app->grid_sids[0]), "%s", app->rt->session.id);
                }
                snprintf(app->status_msg, sizeof(app->status_msg), "Restored 2x2 grid");
            }
            break;
        case FLY_MENU_THEME_SYSTEM:     submit_prompt(app, "/theme system"); break;
        case FLY_MENU_THEME_DARK:       submit_prompt(app, "/theme dark"); break;
        case FLY_MENU_THEME_LIGHT:      submit_prompt(app, "/theme light"); break;
        case FLY_MENU_VIBE_CRISP:       submit_prompt(app, "/vibe crisp"); break;
        case FLY_MENU_VIBE_WARM:        submit_prompt(app, "/vibe warm"); break;
        case FLY_MENU_DEBUG_LOGS:       submit_prompt(app, "/logs"); break;
        case FLY_MENU_HOT_RELOAD:       submit_prompt(app, "/reload"); break;
        case FLY_MENU_MODELS:           submit_prompt(app, "/models"); break;
        case FLY_MENU_COMPACT:          submit_prompt(app, "/compact"); break;
        case FLY_MENU_TITLE:            submit_prompt(app, "/title"); break;
        case FLY_MENU_STATS:            submit_prompt(app, "/stats"); break;
        case FLY_MENU_PLAN:             submit_prompt(app, "/plan"); break;
        case FLY_MENU_MEMORY:           submit_prompt(app, "/memory"); break;
        case FLY_MENU_MCP:              submit_prompt(app, "/mcp"); break;
        case FLY_MENU_LSP:              submit_prompt(app, "/lsp"); break;
        case FLY_MENU_GUARDRAILS:       submit_prompt(app, "/guardrails"); break;
        case FLY_MENU_DELETE_SESSION:   submit_prompt(app, "/delete-session"); break;
        case FLY_MENU_PANE_1:
        case FLY_MENU_PANE_2:
        case FLY_MENU_PANE_3:
        case FLY_MENU_PANE_4: {
            int target = (int)(action - FLY_MENU_PANE_1);
            if (!app->grid_2x2) grid_toggle(app);
            if (!app->is_streaming) {
                grid_select_slot(app, target);
                snprintf(app->status_msg, sizeof(app->status_msg), "Pane %d active", target + 1);
            }
            break;
        }
        case FLY_MENU_HELP:             submit_prompt(app, "/help"); break;
        case FLY_MENU_TOUR:             submit_prompt(app, "/tour"); break;
        case FLY_MENU_EXTEND_DEMO:      submit_prompt(app, "/extend-demo"); break;
        case FLY_MENU_DOCS:             submit_prompt(app, "/docs"); break;
        default: break;
    }
}
#endif

static void run_next_queued(gui_app_t *app, bool failed);

static void drain_agent_events(gui_app_t *app) {
    pthread_mutex_lock(&app->evq.mu);
    ui_ev_t *items = app->evq.items;
    size_t count = app->evq.count;
    app->evq.items = nullptr;
    app->evq.count = 0;
    app->evq.cap = 0;
    pthread_mutex_unlock(&app->evq.mu);

    for (size_t i = 0; i < count; i++) {
        ui_ev_t *e = &items[i];
        switch (e->kind) {
            case UI_EV_THINKING_DELTA: {
                uint32_t *p_prose = nullptr, *p_think = nullptr;
                bool is_act = true;
                fly_block_stream_t *bs = bg_target_blocks(app, e->sid, &p_prose, &p_think, &is_act);
                if (!bs) break;
                fly_ui_block_t *blk = fly_blocks_find(bs, *p_think);
                if (!blk) {
                    blk = fly_blocks_push(bs, FLY_BLK_THINKING, "Thinking", "", true);
                    if (blk) *p_think = blk->id;
                }
                if (blk && e->text) fly_block_append(blk, e->text, strlen(e->text));
                if (is_act) app->auto_scroll |= app->stream_follow;
                break;
            }
            case UI_EV_TEXT_DELTA: {
                uint32_t *p_prose = nullptr, *p_think = nullptr;
                bool is_act = true;
                fly_block_stream_t *bs = bg_target_blocks(app, e->sid, &p_prose, &p_think, &is_act);
                if (!bs) break;
                fly_ui_block_t *blk = fly_blocks_find(bs, *p_prose);
                if (!blk) {
                    blk = fly_blocks_push(bs, FLY_BLK_PROSE, "Assistant", "", false);
                    if (blk) *p_prose = blk->id;
                }
                if (blk && e->text) {
                    size_t tl = strlen(e->text);
                    fly_block_append(blk, e->text, tl);
                    if (is_act) app->stream_chars += tl;
                }
                if (is_act) app->auto_scroll |= app->stream_follow;
                break;
            }
            case UI_EV_TOOL_START: {
                uint32_t *p_prose = nullptr, *p_think = nullptr;
                bool is_act = true;
                fly_block_stream_t *bs = bg_target_blocks(app, e->sid, &p_prose, &p_think, &is_act);
                if (!bs) break;
                (void)fly_blocks_tool_start(bs, e->name, e->id, e->text);
                *p_prose = 0;
                if (is_act) app->auto_scroll |= app->stream_follow;
                break;
            }
            case UI_EV_TOOL_ALLOWED: {
                int s = e->name[0] ? e->name[0] - '0' : -1;
                if (!e->text) break;
                fly_block_stream_t *bs = nullptr;
                if (s >= 4 && s < 4 + FLY_BG_MAX) {
                    const char *bsid = app->bg[s - 4].session_id;
                    bs = (app->rt && strcmp(app->rt->session.id, bsid) == 0) ? &app->blocks : &app->bg[s - 4].blocks;
                } else if (s >= 0 && s < 4) {
                    bs = &app->grid_blocks[s];
                } else {
                    bs = &app->blocks;
                }
                fly_ui_block_t *blk = fly_blocks_find_running(bs, e->id);
                if (blk) {
                    size_t n = fly_utf8_clip(e->text, strlen(e->text), sizeof(blk->allowed_by) - 1);
                    snprintf(blk->allowed_by, sizeof(blk->allowed_by), "%.*s", (int)n, e->text);
                }
                break;
            }
            case UI_EV_TOOL_UPDATE: {
                bool is_act = true;
                fly_block_stream_t *bs = bg_target_blocks(app, e->sid, nullptr, nullptr, &is_act);
                if (!bs) break;
                fly_ui_block_t *blk = fly_blocks_find_running(bs, e->id);
                if (blk && e->text) {
                    fly_block_set_text(blk, e->text, strlen(e->text));
                    if (is_act) app->auto_scroll |= app->stream_follow;
                }
                break;
            }
            case UI_EV_TOOL_END: {
                bool is_act = true;
                fly_block_stream_t *bs = bg_target_blocks(app, e->sid, nullptr, nullptr, &is_act);
                if (!bs) break;
                fly_ui_block_t *blk = fly_blocks_find_running(bs, e->id);
                if (!blk) blk = fly_blocks_tool_start(bs, e->name, e->id, nullptr);
                if (blk) fly_block_tool_end(blk, e->text, e->is_error);
                if (is_act && !e->is_error && app->show_drawer && app->drawer_mode == 2 &&
                    (strcmp(e->name, "edit") == 0 || strcmp(e->name, "write") == 0 || strcmp(e->name, "bash") == 0)) {
                    refresh_workspace_changes(app);
                }
                if (e->is_error) {
                    FLY_LOGW("tool", "%s failed: %.160s", e->name, e->text ? e->text : "");
                } else {
                    FLY_LOGD("tool", "%s ok", e->name);
                }
                if (is_act) app->auto_scroll |= app->stream_follow;
                break;
            }
            case UI_EV_ERROR: {
                bool is_act = true;
                fly_block_stream_t *bs = bg_target_blocks(app, e->sid, nullptr, nullptr, &is_act);
                if (!bs) break;
                FLY_LOGE("agent", "%s", e->text ? e->text : "Unknown error");
                fly_blocks_push(bs, FLY_BLK_ERROR, e->name[0] ? e->name : "Error", e->text ? e->text : "Unknown error", false);
                if (is_act) app->auto_scroll |= app->stream_follow;
                break;
            }
            case UI_EV_WIDGET:
                if (e->text) {
                    char werr[128] = { 0 };
                    fly_widget_tree_t *wt = fly_widget_parse(e->text, strlen(e->text), werr, sizeof(werr));
                    if (wt) fly_blocks_push_viz(&app->blocks, FLY_BLK_WIDGET, wt->title, wt, fly_widget_tree_free);
                    app->auto_scroll |= app->stream_follow;
                }
                break;
            case UI_EV_CHART:
                if (e->text) {
                    char cerr[128] = { 0 };
                    fly_viz_chart_t *vc = fly_viz_chart_parse(e->text, strlen(e->text), cerr, sizeof(cerr));
                    if (vc) fly_blocks_push_viz(&app->blocks, FLY_BLK_CHART, vc->title, vc, fly_viz_chart_free);
                    app->auto_scroll |= app->stream_follow;
                }
                break;
            case UI_EV_WORKSPACE_DIR:
                if (e->text && e->text[0] && app->rt) {
                    if (fly_runtime_set_cwd(app->rt, e->text) == FLY_OK) {
                        snprintf(app->launch_cwd, sizeof(app->launch_cwd), "%s", app->rt->cwd);
                        save_last_workspace_dir(app->rt->cwd);
                        refresh_sessions(app);
                        if (app->rt->project_doc_count > 0) {
                            snprintf(app->status_msg, sizeof(app->status_msg), "Workspace set (+%zu project doc%s)",
                                     app->rt->project_doc_count, app->rt->project_doc_count == 1 ? "" : "s");
                        } else {
                            snprintf(app->status_msg, sizeof(app->status_msg), "Workspace: %.60s", app->rt->cwd);
                        }
                    } else {
                        snprintf(app->status_msg, sizeof(app->status_msg), "Invalid folder");
                    }
                }
                break;
            case UI_EV_EXPORT_DIR:
                if (e->text && e->text[0]) {
                    snprintf(app->exp_dir, sizeof(app->exp_dir), "%s", e->text);
                    app->exp_dir_len = strlen(app->exp_dir);
                    app->exp_dir_caret = app->exp_dir_len;
                    while (app->exp_dir_len > 1 && app->exp_dir[app->exp_dir_len - 1] == '/') {
                        app->exp_dir[--app->exp_dir_len] = '\0';
                        app->exp_dir_caret = app->exp_dir_len;
                    }
                    input_sel_clear(app);
                    snprintf(app->status_msg, sizeof(app->status_msg), "Selected folder");
                }
                break;
            case UI_EV_APPROVAL_REQ:
                approval_show_pending(app);
                break;
            case UI_EV_SESSION_TITLE:
                if (app->title_worker_active) {
                    pthread_join(app->title_worker, nullptr);
                    app->title_worker_active = false;
                }
                if (!e->is_error && e->name[0] && e->text && e->text[0] && app->rt && app->rt->store) {
                    if (fly_store_session_set_name(app->rt->store, e->name, e->text) == FLY_OK) {
                        if (strcmp(app->rt->session.id, e->name) == 0) {
                            snprintf(app->rt->session.name, sizeof(app->rt->session.name), "%s", e->text);
                            update_window_title(app);
                            snprintf(app->status_msg, sizeof(app->status_msg), "Title: %.80s", e->text);
                        }
                        refresh_sessions(app);
                    }
                }
                break;
            case UI_EV_QUAD_TEXT: {
                int s = atoi(e->name);
                if (s >= 0 && s < 4 && e->text && e->text[0]) {
                    if (app->qworkers[s].prose_blk_id == 0) {
                        fly_ui_block_t *pb = fly_blocks_push(&app->grid_blocks[s], FLY_BLK_PROSE, "Assistant", e->text, false);
                        if (pb) app->qworkers[s].prose_blk_id = pb->id;
                    } else {
                        fly_ui_block_t *pb = fly_blocks_find(&app->grid_blocks[s], app->qworkers[s].prose_blk_id);
                        if (pb) fly_block_append(pb, e->text, strlen(e->text));
                    }
                }
                break;
            }
            case UI_EV_QUAD_TOOL_START:
            case UI_EV_QUAD_TOOL_END: {
                /* name is the slot digit followed by the tool name */
                int s = e->name[0] - '0';
                if (s < 0 || s >= 4) break;
                fly_block_stream_t *gb = &app->grid_blocks[s];
                if (e->kind == UI_EV_QUAD_TOOL_START) {
                    (void)fly_blocks_tool_start(gb, e->name + 1, e->id, e->text);
                    app->qworkers[s].prose_blk_id = 0;
                } else {
                    fly_ui_block_t *tb = fly_blocks_find_running(gb, e->id);
                    if (tb) fly_block_tool_end(tb, e->text, e->is_error);
                }
                break;
            }
            case UI_EV_MODELS_DONE:
                if (app->models_worker_active) {
                    pthread_join(app->models_worker, nullptr);
                    app->models_worker_active = false;
                }
                app->models_loading = false;
                if (app->models_mu_init) {
                    pthread_mutex_lock(&app->models_mu);
                    free_models_list(app);
                    app->models_list = app->pending_models_list;
                    app->models_count = app->pending_models_count;
                    app->pending_models_list = nullptr;
                    app->pending_models_count = 0;
                    snprintf(app->models_msg, sizeof(app->models_msg), "%s", app->pending_models_msg);
                    pthread_mutex_unlock(&app->models_mu);
                }
                break;
            case UI_EV_GIT_OP_DONE:
                if (app->git_op_active) {
                    pthread_join(app->git_op_worker, nullptr);
                    app->git_op_active = false;
                }
                snprintf(app->status_msg, sizeof(app->status_msg), "%s", e->text ? e->text : (e->is_error ? "Git error" : "Done"));
                if (!e->is_error) {
                    if (e->text && strcmp(e->text, "Committed changes") == 0) {
                        tour_mark(app, FLY_TOUR_COMMIT);
                        app->git_commit_buf[0] = '\0';
                        app->git_commit_len = 0;
                        app->git_commit_caret = 0;
                        app->focus = FOCUS_COMPOSER;
                    }
                    refresh_workspace_changes(app);
                }
                break;
            case UI_EV_SAVE_DONE:
                if (e->is_error) {
                    snprintf(app->status_msg, sizeof(app->status_msg), "Save failed: %s", e->text ? e->text : "error");
                } else {
                    const char *base = e->text ? strrchr(e->text, '/') : nullptr;
                    snprintf(app->status_msg, sizeof(app->status_msg), "Saved %s", base ? (base + 1) : (e->text ? e->text : "file"));
                }
                break;
            case UI_EV_MODEL_TEST_DONE:
                if (app->model_test_active) {
                    pthread_join(app->model_test_worker, nullptr);
                    app->model_test_active = false;
                }
                app->model_test_running = false;
                app->model_test_ok = !e->is_error;
                snprintf(app->model_test_msg, sizeof(app->model_test_msg), "%s", e->text ? e->text : (e->is_error ? "Failed" : "OK"));
                snprintf(app->status_msg, sizeof(app->status_msg), "%s", e->is_error ? "Model test failed" : "Model test OK");
                break;
            case UI_EV_REMOTE_DONE: {
                if (app->remote_worker_active) {
                    pthread_join(app->remote_worker, nullptr);
                    app->remote_worker_active = false;
                }
                app->remote_busy = false;
                app->remote_msg_ok = !e->is_error;
                snprintf(app->remote_msg, sizeof(app->remote_msg), "%s", e->text ? e->text : (e->is_error ? "SSH failed" : "OK"));
                typedef struct rem_res_hdr {
                    int                     op;
                    char                    name[64];
                    fly_remote_conn_t      *conn;
                    fly_remote_state_t      state;
                    fly_workspace_record_t *ws_list;
                    size_t                  ws_count;
                    fly_session_record_t   *sess_list;
                    size_t                  sess_count;
                    fly_remote_msg_t       *msgs;
                    size_t                  msg_count;
                    fly_remote_dir_list_t   dirs;
                } rem_res_hdr_t;
                rem_res_hdr_t *rr = (rem_res_hdr_t *)app->pending_remote_result;
                app->pending_remote_result = nullptr;
                int rem_op = rr ? rr->op : -1;
                if (rr != nullptr) {
                    if (!e->is_error) {
                        if (rr->op == 1) { /* connect */
                            if (app->remote_conn) fly_remote_disconnect(app->remote_conn);
                            app->remote_conn = rr->conn;
                            rr->conn = nullptr;
                            snprintf(app->remote_active_name, sizeof(app->remote_active_name), "%s", rr->name);
                            app->remote_state = rr->state;
                            free(app->remote_workspaces);
                            app->remote_workspaces = rr->ws_list;
                            app->remote_ws_count = rr->ws_count;
                            rr->ws_list = nullptr;
                            rr->ws_count = 0;
                            free(app->remote_sessions);
                            app->remote_sessions = rr->sess_list;
                            app->remote_session_count = rr->sess_count;
                            rr->sess_list = nullptr;
                            rr->sess_count = 0;
                            replay_remote_messages(app, rr->msgs, rr->msg_count);
                            app->show_sidebar = true;
                            app->sidebar_tab = 2;
                            app->focus = FOCUS_COMPOSER;
                            app->rem_xray_sid[0] = '\0';
                            app->xray_turn_idx = 0;
                            snprintf(app->status_msg, sizeof(app->status_msg), "Connected to %s", rr->name);
                        } else if (rr->op == 2 || rr->op == 3) { /* ws_open / set_cwd */
                            app->remote_state = rr->state;
                            app->show_remote_dirs = false;
                            if (rr->sess_list) {
                                free(app->remote_sessions);
                                app->remote_sessions = rr->sess_list;
                                app->remote_session_count = rr->sess_count;
                                rr->sess_list = nullptr;
                                rr->sess_count = 0;
                            }
                            replay_remote_messages(app, rr->msgs, rr->msg_count);
                            app->rem_xray_sid[0] = '\0';
                            app->xray_turn_idx = 0;
                            snprintf(app->status_msg, sizeof(app->status_msg), "Remote folder: %.60s", rr->state.cwd);
                        } else if (rr->op == 4) { /* list_dirs */
                            fly_remote_dir_list_free(&app->remote_dirs);
                            app->remote_dirs = rr->dirs;
                            memset(&rr->dirs, 0, sizeof(rr->dirs));
                            app->remote_dirs_err[0] = '\0';
                            app->show_remote_dirs = true;
                        } else if (rr->op == 5) { /* new_session */
                            if (rr->state.session_id[0])
                                snprintf(app->remote_state.session_id, sizeof(app->remote_state.session_id), "%s", rr->state.session_id);
                            if (rr->state.cwd[0])
                                snprintf(app->remote_state.cwd, sizeof(app->remote_state.cwd), "%s", rr->state.cwd);
                            snprintf(app->remote_state.workspace_id, sizeof(app->remote_state.workspace_id), "%s", rr->state.workspace_id);
                            snprintf(app->remote_state.workspace_name, sizeof(app->remote_state.workspace_name), "%s", rr->state.workspace_name);
                            app->remote_state.session_name[0] = '\0';
                            if (rr->sess_list) {
                                free(app->remote_sessions);
                                app->remote_sessions = rr->sess_list;
                                app->remote_session_count = rr->sess_count;
                                rr->sess_list = nullptr;
                                rr->sess_count = 0;
                            }
                            clear_blocks_with_textures(app);
                            app->rem_xray_sid[0] = '\0';
                            app->xray_turn_idx = 0;
                            snprintf(app->status_msg, sizeof(app->status_msg), "New remote session");
                        } else if (rr->op == 6) { /* switch_session + get_messages */
                            app->remote_state = rr->state;
                            replay_remote_messages(app, rr->msgs, rr->msg_count);
                            app->rem_xray_sid[0] = '\0';
                            app->xray_turn_idx = 0;
                            app->auto_scroll = true;
                            snprintf(app->status_msg, sizeof(app->status_msg), "Loaded remote session");
                        } else if (rr->op == 7) { /* refresh session list */
                            if (rr->sess_list) {
                                free(app->remote_sessions);
                                app->remote_sessions = rr->sess_list;
                                app->remote_session_count = rr->sess_count;
                                rr->sess_list = nullptr;
                                rr->sess_count = 0;
                            }
                        }
                    } else if (rr->op == 4) {
                        snprintf(app->remote_dirs_err, sizeof(app->remote_dirs_err), "%s", app->remote_msg);
                    }
                    if (rr->conn) fly_remote_disconnect(rr->conn);
                    free(rr->ws_list);
                    free(rr->sess_list);
                    fly_remote_msg_array_free(rr->msgs, rr->msg_count);
                    fly_remote_dir_list_free(&rr->dirs);
                    free(rr);
                }
                if (e->is_error && rem_op != 7) snprintf(app->status_msg, sizeof(app->status_msg), "SSH: %.80s", app->remote_msg);
                break;
            }
            case UI_EV_HOT_MOD_DONE: {
                if (app->hot_mod_worker_active) {
                    pthread_join(app->hot_mod_worker, nullptr);
                    app->hot_mod_worker_active = false;
                }
                app->hot_mod_running = false;
                fly_hot_mod_result_t *res = (fly_hot_mod_result_t *)app->pending_hot_result;
                app->pending_hot_result = nullptr;
                if (e->is_error || !res) {
                    FLY_LOGE("hot", "failed %s: %s", e->name, e->text ? e->text : "error");
                    fly_blocks_push(&app->blocks, FLY_BLK_ERROR, "Module Hot Reload Failed",
                                    e->text ? e->text : "compile/dlopen error — previous module active", false);
                    snprintf(app->status_msg, sizeof(app->status_msg), "Hot reload failed (%s)", e->name);
                    app->auto_scroll |= app->stream_follow;
                } else {
                    fly_status_t ast = fly_hot_reload_activate(app->rt, res);
                    if (ast == FLY_OK) {
                        char okmsg[160];
                        snprintf(okmsg, sizeof(okmsg), "Hot-reloaded %s (gen %u, %ums)",
                                 res->mod_name, res->generation, res->elapsed_ms);
                        FLY_LOGI("hot", "%s", okmsg);
                        snprintf(app->status_msg, sizeof(app->status_msg), "%s", okmsg);
                        if (app->show_drawer && app->drawer_mode == 6 && app->active_app_name[0]) {
                            const fly_ui_widget_def_t *rwd = fly_host_ui_widget_find(app->rt->ext_state, app->active_app_name);
                            if (rwd && rwd->render_json) {
                                fly_buf_t jb;
                                fly_buf_init(&jb);
                                if (rwd->render_json(app->active_app_args, rwd->user_ctx, &jb) == FLY_OK && jb.data) {
                                    char werr[128] = { 0 };
                                    fly_widget_tree_t *nwt = fly_widget_parse(jb.data, jb.len, werr, sizeof(werr));
                                    if (nwt) {
                                        snprintf(nwt->app_name, sizeof(nwt->app_name), "%s", app->active_app_name);
                                        snprintf(nwt->app_args, sizeof(nwt->app_args), "%s", app->active_app_args);
                                        fly_widget_tree_free(app->active_app_tree);
                                        app->active_app_tree = nwt;
                                    }
                                }
                                fly_buf_free(&jb);
                            }
                        }
                    } else {
                        FLY_LOGE("hot", "activate failed %s: %s", res->sym, res->err);
                        fly_blocks_push(&app->blocks, FLY_BLK_ERROR, "Module Activate Failed",
                                        res->err[0] ? res->err : fly_status_str(ast), false);
                        snprintf(app->status_msg, sizeof(app->status_msg), "Activate failed (%s)", res->sym);
                        app->auto_scroll |= app->stream_follow;
                    }
                }
                free(res);
                break;
            }
            case UI_EV_RELOAD_DONE:
                if (app->reload_worker_active) {
                    pthread_join(app->reload_worker, nullptr);
                    app->reload_worker_active = false;
                }
                app->reload_running = false;
                if (e->is_error) {
                    fly_blocks_push(&app->blocks, FLY_BLK_ERROR, "Hot Reload Failed",
                                    e->text ? e->text : "Build failed — existing binary untouched", false);
                    snprintf(app->status_msg, sizeof(app->status_msg), "Reload failed — see error block / /logs");
                    app->auto_scroll |= app->stream_follow;
                } else if (app->is_streaming || any_bg_running(app) || any_quad_running(app)) {
                    app->reload_when_idle = true;
                    snprintf(app->status_msg, sizeof(app->status_msg), "Build ready — reloading when turn finishes");
                } else {
                    if (save_reload_state(app)) {
                        app->pending_exec_restart = true;
                    } else {
                        snprintf(app->status_msg, sizeof(app->status_msg), "Rebuilt — restart app to apply");
                    }
                }
                break;
            case UI_EV_MENU_ACTION:
#ifdef __APPLE__
                handle_menu_action(app, (fly_menu_action_t)strtoul(e->name, nullptr, 10));
#endif
                break;
            case UI_EV_CHANGES_DONE:
                if (app->changes_worker_active) {
                    pthread_join(app->changes_worker, nullptr);
                    app->changes_worker_active = false;
                }
                app->changes_loading = false;
                if (app->changes_mu_init) {
                    pthread_mutex_lock(&app->changes_mu);
                    fly_git_changes_free(&app->git_changes);
                    app->git_changes = app->pending_git_changes;
                    memset(&app->pending_git_changes, 0, sizeof(app->pending_git_changes));
                    pthread_mutex_unlock(&app->changes_mu);
                    memset(app->changes_hunk_state, 0, sizeof(app->changes_hunk_state));
                    snprintf(app->changes_msg, sizeof(app->changes_msg), "%s", app->git_changes.summary);
                }
                if (app->show_drawer && app->drawer_mode == 2 &&
                    (app->git_changes.unstaged_len > 0 || app->git_changes.staged_len > 0 || app->git_changes.untracked_count > 0)) {
                    tour_mark(app, FLY_TOUR_REVIEW);
                }
                break;
            case UI_EV_QUAD_DONE: {
                int s = atoi(e->name);
                if (s >= 0 && s < 4) {
                    if (app->qworkers[s].active) {
                        pthread_join(app->qworkers[s].thread, nullptr);
                        app->qworkers[s].active = false;
                    }
                    bool stopped = app->qworkers[s].abort_req;
                    bool failed = !stopped && e->is_error && e->text && e->text[0];
                    app->qworkers[s].running = false;
                    app->qworkers[s].prose_blk_id = 0;
                    fly_blocks_stop_running(&app->grid_blocks[s]);
                    if (failed) fly_blocks_push(&app->grid_blocks[s], FLY_BLK_ERROR, "Error", e->text, false);
                    if (s == app->grid_active && strcmp(app->grid_sids[s], app->rt->session.id) == 0) {
                        load_session_blocks(app, app->grid_sids[s]);
                        /* The active pane shows app->blocks, which the reload just rebuilt without the error. */
                        if (failed) fly_blocks_push(&app->blocks, FLY_BLK_ERROR, "Error", e->text, false);
                    }
                    refresh_sessions(app);
                    if (!stopped && !e->is_error) tour_mark(app, FLY_TOUR_ASK);
                    if (stopped) {
                        if (app->q_queue_len[s] > 0) {
                            snprintf(app->status_msg, sizeof(app->status_msg), "Pane %d stopped, %zu queued prompt%s paused",
                                     s + 1, app->q_queue_len[s], app->q_queue_len[s] == 1 ? "" : "s");
                        } else {
                            snprintf(app->status_msg, sizeof(app->status_msg), "Pane %d stopped", s + 1);
                        }
                    } else if (app->q_queue_len[s] > 0) {
                        char *qp = app->q_prompt_queue[s][0];
                        if (app->q_queue_len[s] > 1) {
                            memmove(&app->q_prompt_queue[s][0], &app->q_prompt_queue[s][1],
                                    (app->q_queue_len[s] - 1u) * sizeof(char *));
                        }
                        app->q_queue_len[s]--;
                        (void)launch_quad_worker(app, s, qp);
                        free(qp);
                    } else {
                        snprintf(app->status_msg, sizeof(app->status_msg), failed ? "Pane %d failed" : "Pane %d done", s + 1);
                    }
                }
                break;
            }
            case UI_EV_RUN_DONE: {
                if (e->sid[0] != '\0') {
                    int bi = bg_find_slot_by_sid(app, e->sid);
                    bool stopped = false;
                    bool is_act = (app->rt && strcmp(app->rt->session.id, e->sid) == 0);
                    fly_block_stream_t *bs = is_act ? &app->blocks : (bi >= 0 ? &app->bg[bi].blocks : nullptr);
                    uint32_t prose_id = is_act ? app->active_prose_id : (bi >= 0 ? app->bg[bi].prose_blk_id : 0);
                    if (bi >= 0) {
                        if (app->bg[bi].active) {
                            pthread_join(app->bg[bi].thread, nullptr);
                            app->bg[bi].active = false;
                        }
                        stopped = app->bg[bi].abort_req;
                        app->bg[bi].running = false;
                    }
                    if (bs) {
                        fly_blocks_stop_running(bs);
                        if (!stopped && e->is_error && e->text && e->text[0]) {
                            fly_blocks_push(bs, FLY_BLK_ERROR, "Agent Error", e->text, false);
                        } else if (!stopped && prose_id != 0) {
                            fly_ui_block_t *pb = fly_blocks_find(bs, prose_id);
                            if (pb && pb->text && (strstr(pb->text, "```") != nullptr || strstr(pb->text, "<svg") != nullptr || strstr(pb->text, "<SVG") != nullptr)) {
                                char *full = strdup(pb->text);
                                if (full) {
                                    if (bs->count > 0 && bs->items[bs->count - 1].id == pb->id) {
                                        free(pb->text);
                                        bs->count--;
                                    }
                                    fly_blocks_append_markdown(bs, full);
                                    free(full);
                                }
                            }
                        }
                    }
                    if (bi >= 0 && !is_act) {
                        fly_blocks_destroy(&app->bg[bi].blocks);
                    }
                    if (!e->is_error && !stopped && prose_id != 0) tour_mark(app, FLY_TOUR_ASK);
                    refresh_sessions(app);
                    if (is_act) {
                        app->is_streaming = app->shell_running;
                        app->active_prose_id = 0;
                        app->active_think_id = 0;
                        snprintf(app->status_msg, sizeof(app->status_msg), "%s", stopped ? "Stopped" : (e->is_error ? "Error" : "Ready"));
                        if (!e->is_error) (void)maybe_start_title_job(app, false);
                        app->auto_scroll |= app->stream_follow;
                        run_next_queued(app, e->is_error);
                    } else {
                        const char *sn = e->sid;
                        for (size_t si = 0; si < app->session_count; si++) {
                            if (strcmp(app->sessions[si].id, e->sid) == 0 && app->sessions[si].name[0]) {
                                sn = app->sessions[si].name;
                                break;
                            }
                        }
                        snprintf(app->status_msg, sizeof(app->status_msg), "%s: %.40s",
                                 stopped ? "Stopped" : (e->is_error ? "Error in" : "Finished"), sn);
                    }
                    break;
                }
                if (app->worker_active) {
                    pthread_join(app->worker, nullptr);
                    app->worker_active = false;
                }
                app->is_streaming = false;
                fly_blocks_stop_running(&app->blocks);
                if (app->main_stopped) {
                    /* The user asked for this; the partial reply stays and no error is shown. */
                } else if (e->is_error && e->text && e->text[0]) {
                    fly_blocks_push(&app->blocks, FLY_BLK_ERROR, "Agent Error", e->text, false);
                } else if (app->active_prose_id != 0) {
                    /* Re-parse completed streaming prose so code/diff/fly-ui/<svg> render richly right away! */
                    fly_ui_block_t *pb = fly_blocks_find(&app->blocks, app->active_prose_id);
                    if (pb && pb->text && (strstr(pb->text, "```") != nullptr || strstr(pb->text, "<svg") != nullptr || strstr(pb->text, "<SVG") != nullptr)) {
                        char *full = strdup(pb->text);
                        if (full) {
                            /* Remove the trailing raw prose block before pushing parsed rich blocks. */
                            if (app->blocks.count > 0 && app->blocks.items[app->blocks.count - 1].id == pb->id) {
                                free(pb->text);
                                app->blocks.count--;
                            }
                            fly_blocks_append_markdown(&app->blocks, full);
                            free(full);
                        }
                    }
                } else if (app->rt->last_assistant_text && app->active_prose_id == 0) {
                    /* Slash command output or non-streamed reply. */
                    fly_blocks_append_markdown(&app->blocks, app->rt->last_assistant_text);
                }
                if (!e->is_error && !app->main_stopped && app->active_prose_id != 0) tour_mark(app, FLY_TOUR_ASK);
                app->active_prose_id = 0;
                app->active_think_id = 0;
                snprintf(app->status_msg, sizeof(app->status_msg), "%s", app->main_stopped ? "Stopped" : (e->is_error ? "Error" : "Ready"));
                refresh_sessions(app);
                if (app->remote_conn) {
                    app->rem_xray_sid[0] = '\0';
                    if (!app->remote_busy) start_remote_op(app, 7, nullptr, nullptr, false);
                }
                if (!e->is_error) (void)maybe_start_title_job(app, false);
                app->auto_scroll |= app->stream_follow;
                run_next_queued(app, e->is_error);
                break;
            }
            case UI_EV_SHELL_DONE: {
                if (app->worker_active) {
                    pthread_join(app->worker, nullptr);
                    app->worker_active = false;
                }
                app->is_streaming = false;
                app->shell_running = false;
                if (app->shell_hist_id && !app->main_stopped) {
                    (void)fly_store_history_finish(app->rt->store, app->shell_hist_id, !e->is_error, fly_now_ms() - app->stream_start_ms);
                }
                fly_ui_block_t *sb = fly_blocks_find_running(&app->blocks, e->id);
                if (sb) {
                    fly_block_tool_end(sb, e->text, e->is_error);
                    sb->collapsed = false;
                }
                snprintf(app->status_msg, sizeof(app->status_msg), app->main_stopped ? "Command stopped" : (e->is_error ? "Command failed" : "Command done"));
                app->ghost_for[0] = '\0';
                for (size_t i = app->history.count; !app->main_stopped && app->shell_cmd && i-- > 0;) {
                    history_item_t *hi = &app->history.items[i];
                    if (hi->text[0] != '!' || strcmp(hi->text + 1 + strspn(hi->text + 1, " "), app->shell_cmd) != 0) continue;
                    hi->ok = !e->is_error;
                    break;
                }
                if (e->is_error && app->shell_hist_id && !app->main_stopped) {
                    bool fix = false;
                    char *s = fly_store_history_suggest(app->rt->store, app->shell_cwd, "", &fix);
                    if (s && fix) snprintf(app->status_msg, sizeof(app->status_msg), "Command failed. Type ! for a fix: %.*s", (int)fly_utf8_clip(s, strlen(s), 100), s);
                    free(s);
                }
                app->auto_scroll |= app->stream_follow;
                refresh_workspace_changes(app);
                run_next_queued(app, false);
                break;
            }
            case UI_EV_HISTORY_JOB_DONE:
                pthread_join(app->history_worker, nullptr);
                app->history_worker_active = false;
                app->ghost_for[0] = '\0';
                if (strcmp(e->name, "test") == 0) {
                    fly_blocks_append_markdown(&app->blocks, e->text ? e->text : "");
                    app->auto_scroll = true;
                    snprintf(app->status_msg, sizeof(app->status_msg), "Suggestions tested");
                } else {
                    if (!e->is_error) history_load(&app->history, app->rt->store, app->rt->db_path);
                    snprintf(app->status_msg, sizeof(app->status_msg), "%s", e->text ? e->text : "");
                }
                break;
            case UI_EV_COMPACT_DONE:
                if (app->worker_active) {
                    pthread_join(app->worker, nullptr);
                    app->worker_active = false;
                }
                app->is_streaming = false;
                app->compacting = false;
                if (app->main_stopped) {
                    snprintf(app->status_msg, sizeof(app->status_msg), "Compaction stopped, nothing changed");
                } else {
                    fly_ui_block_t *cb = fly_blocks_push(&app->blocks, FLY_BLK_PROSE, e->name, e->text ? e->text : "", false);
                    if (cb && !e->is_error) snprintf(cb->meta, sizeof(cb->meta), "compaction #%u", app->rt->compact_count);
                    snprintf(app->status_msg, sizeof(app->status_msg), "%s", e->is_error ? "Not compacted" : "Compacted context");
                    app->auto_scroll |= app->stream_follow;
                }
                run_next_queued(app, false);
                break;
        }
        free(e->text);
    }
    free(items);
}

/* After a run ends: the next queued prompt, or a reload that was waiting. A stop leaves the queue paused. */
/* A stop or failure pauses the queue, but never holds back a waiting reload. */
static void run_next_queued(gui_app_t *app, bool failed) {
    char *next = (failed || app->main_stopped) ? nullptr : prompt_queue_pop(app);
    if (next) {
        launch_single_prompt(app, next);
        free(next);
    } else if (app->reload_when_idle) {
        app->reload_when_idle = false;
        if (save_reload_state(app)) app->pending_exec_restart = true;
    }
}

static const char *thinking_name(fly_thinking_level_t lvl) {
    switch (lvl) {
        case FLY_THINKING_OFF:     return "off";
        case FLY_THINKING_MINIMAL: return "minimal";
        case FLY_THINKING_LOW:     return "low";
        case FLY_THINKING_MEDIUM:  return "medium";
        case FLY_THINKING_HIGH:    return "high";
        case FLY_THINKING_XHIGH:   return "xhigh";
        case FLY_THINKING_MAX:     return "max";
    }
    return "medium";
}

static void cycle_thinking(gui_app_t *app) {
    static const char *const k_levels[] = { "off", "low", "medium", "high", "max" };
    const char *cur = thinking_name(app->rt->agent.config.thinking_level);
    int next = 0;
    for (int i = 0; i < 5; i++) {
        if (strcmp(cur, k_levels[i]) == 0) { next = (i + 1) % 5; break; }
    }
    (void)fly_runtime_set_thinking(app->rt, k_levels[next]);
}

static void open_config_modal(gui_app_t *app);
static void open_export_modal(gui_app_t *app, fly_export_fmt_t fmt);

static char g_theme_save_str[16] = { 0 };
static char g_style_save_str[16] = { 0 };
static bool persist_config_toml(const fly_runtime_t *rt, const char *prov, const char *model, const char *base_url);

static void tour_open(gui_app_t *app) {
    app->show_drawer = true;
    app->drawer_mode = 1;
    size_t total = fly_tour_step_count();
    if (app->tour_active_idx >= total) app->tour_active_idx = 0;
    /* Jump to first unfinished step when opening if current is already done. */
    if (fly_tour_is_done(app->tour_done_mask, app->tour_active_idx)) {
        for (size_t i = 0; i < total; i++) {
            if (!fly_tour_is_done(app->tour_done_mask, i)) {
                app->tour_active_idx = i;
                break;
            }
        }
    }
    snprintf(app->status_msg, sizeof(app->status_msg), "Tour open (%zu/%zu)",
             fly_tour_done_count(app->tour_done_mask), total);
}

static void submit_prompt(gui_app_t *app, const char *raw);

static void composer_replace(gui_app_t *app, const char *text);

static void tour_run_step(gui_app_t *app, size_t idx) {
    const fly_tour_step_t *st = fly_tour_step_at(idx);
    if (!st) return;
    app->tour_active_idx = idx;
    if (st->before) submit_prompt(app, st->before);
    if (st->action == FLY_TOUR_ACT_COMMAND) {
        submit_prompt(app, st->payload);
    } else {
        composer_replace(app, st->payload);
        snprintf(app->status_msg, sizeof(app->status_msg), "Press Enter to send");
    }
}

static bool open_mini_app(gui_app_t *app, const char *name, const char *args, bool inline_mode) {
    if (!app || !app->rt || !app->rt->ext_state) return false;
    const fly_ui_widget_def_t *wd = (name && name[0])
        ? fly_host_ui_widget_find(app->rt->ext_state, name)
        : fly_host_ui_widget_at(app->rt->ext_state, 0);
    if (!wd || !wd->name || !wd->render_json) return false;
    fly_buf_t jb;
    fly_buf_init(&jb);
    if (wd->render_json(args ? args : "", wd->user_ctx, &jb) != FLY_OK || !jb.data) {
        fly_buf_free(&jb);
        return false;
    }
    char werr[128] = { 0 };
    fly_widget_tree_t *wt = fly_widget_parse(jb.data, jb.len, werr, sizeof(werr));
    fly_buf_free(&jb);
    if (!wt) {
        FLY_LOGW("mini-app", "parse failed for %s: %s", wd->name, werr);
        return false;
    }
    snprintf(wt->app_name, sizeof(wt->app_name), "%s", wd->name);
    snprintf(wt->app_args, sizeof(wt->app_args), "%s", args ? args : "");
    if (inline_mode) {
        persist_widget_entry(app, wt);
        fly_blocks_push_viz(&app->blocks, FLY_BLK_WIDGET, wt->title, wt, fly_widget_tree_free);
        app->auto_scroll = true;
        return true;
    }
    fly_widget_tree_free(app->active_app_tree);
    app->active_app_tree = wt;
    snprintf(app->active_app_name, sizeof(app->active_app_name), "%s", wd->name);
    snprintf(app->active_app_args, sizeof(app->active_app_args), "%s", args ? args : "");
    app->show_drawer = true;
    app->drawer_mode = 6;
    if (app->drawer_w < 400.0f) app->drawer_w = 400.0f;
    snprintf(app->status_msg, sizeof(app->status_msg), "Mini-app: %s", wd->title ? wd->title : wd->name);
    return true;
}

static bool dispatch_mini_app_action(gui_app_t *app, fly_widget_tree_t **tree_slot, const char *action_json) {
    if (!app || !app->rt || !app->rt->ext_state || !tree_slot || !*tree_slot) return false;
    const char *aname = (*tree_slot)->app_name;
    if (!aname[0]) return false;
    const fly_ui_widget_def_t *wd = fly_host_ui_widget_find(app->rt->ext_state, aname);
    if (!wd) return false;
    fly_buf_t jb;
    fly_buf_init(&jb);
    fly_status_t st = wd->on_action
        ? wd->on_action(action_json ? action_json : "", wd->user_ctx, &jb)
        : (wd->render_json ? wd->render_json(action_json ? action_json : "", wd->user_ctx, &jb) : FLY_ERR_NOT_FOUND);
    if (st != FLY_OK || !jb.data) {
        fly_buf_free(&jb);
        return false;
    }
    char werr[128] = { 0 };
    fly_widget_tree_t *nwt = fly_widget_parse(jb.data, jb.len, werr, sizeof(werr));
    fly_buf_free(&jb);
    if (!nwt) {
        FLY_LOGW("mini-app", "action re-render failed for %s: %s", aname, werr);
        return false;
    }
    snprintf(nwt->app_name, sizeof(nwt->app_name), "%s", (*tree_slot)->app_name);
    snprintf(nwt->app_args, sizeof(nwt->app_args), "%s", (*tree_slot)->app_args);
    fly_widget_tree_free(*tree_slot);
    *tree_slot = nwt;
    return true;
}

static bool set_tool_mode(gui_app_t *app, const char *mode);
static void set_short_output(gui_app_t *app, bool on);
static void template_insert(gui_app_t *app, const char *name, const char *body);
static void composer_submit(gui_app_t *app);

/* Restore `tree`, keeping a snapshot of the current files so it can be undone. */
static bool rewind_files(gui_app_t *app, const char *cwd, const char *tree, char *err, size_t err_cap) {
    char safety[64] = "", from_sid[64], dir[1024];
    snprintf(from_sid, sizeof(from_sid), "%s", app->rt->session.id);
    snprintf(dir, sizeof(dir), "%s", cwd);
    if (any_quad_running(app) || app->is_streaming) {
        snprintf(err, err_cap, "Stop all agents before rewinding files");
        return false;
    }
    if (fly_checkpoint_capture(dir, safety) != FLY_OK || !safety[0]) {
        snprintf(err, err_cap, "Couldn't snapshot the current files, so nothing was changed");
        return false;
    }
    char ck_id[64];
    snprintf(ck_id, sizeof(ck_id), "pre-rewind-%llu", (unsigned long long)fly_now_ms());
    (void)fly_store_checkpoint_set(app->rt->store, from_sid, ck_id, dir, safety);
    if (fly_checkpoint_restore(dir, tree, err, err_cap) != FLY_OK) {
        if (!err[0]) snprintf(err, err_cap, "git restore failed");
        return false;
    }
    undo_commit(app);
    snprintf(app->undo.sid, sizeof(app->undo.sid), "%s", from_sid);
    snprintf(app->undo.path, sizeof(app->undo.path), "%s", dir);
    snprintf(app->undo.tree, sizeof(app->undo.tree), "%s", safety);
    undo_offer(app, UNDO_REWIND, "Files rewound");
    tour_mark(app, FLY_TOUR_REWIND);
    if (app->show_drawer && app->drawer_mode == 2) refresh_workspace_changes(app);
    return true;
}

static void undo_run(gui_app_t *app) {
    char sid[64], err[256] = "";
    snprintf(sid, sizeof(sid), "%s", app->undo.sid);
    switch (app->undo.kind) {
        case UNDO_NONE:
            return;
        case UNDO_DELETE_SESSION:
            app->undo.kind = UNDO_NONE;
            refresh_sessions(app);
            if (!app->is_streaming) open_session_in_ui(app, sid);
            snprintf(app->status_msg, sizeof(app->status_msg), "Session restored");
            break;
        case UNDO_REWIND:
            if (fly_checkpoint_restore(app->undo.path, app->undo.tree, err, sizeof(err)) != FLY_OK) {
                snprintf(app->status_msg, sizeof(app->status_msg), "Undo failed: %.120s", err[0] ? err : "git restore failed");
                break;
            }
            if (!app->is_streaming && strcmp(app->rt->session.id, sid) != 0) open_session_in_ui(app, sid);
            snprintf(app->status_msg, sizeof(app->status_msg), "Rewind undone");
            refresh_workspace_changes(app);
            break;
        case UNDO_HUNK_REVERT:
            if (fly_diff_apply_hunk(app->undo.path, app->undo.diff, app->undo.diff_len, app->undo.hunk, false, err, sizeof(err))) {
                snprintf(app->status_msg, sizeof(app->status_msg), "Change restored");
            } else {
                snprintf(app->status_msg, sizeof(app->status_msg), "Undo failed: %.120s", err[0] ? err : "file changed since");
            }
            refresh_workspace_changes(app);
            break;
    }
    undo_commit(app);
}

/* A pane can belong to another repo than the open session, so use the repo its worktree lives in. */
static bool worktree_repo(const gui_app_t *app, int s, char out[1024]) {
    snprintf(out, 1024, "%s", app->grid_wt_paths[s]);
    char *cut = strstr(out, "/.fly-worktrees/");
    if (!cut) return false;
    *cut = '\0';
    return true;
}

static bool drop_worktree(gui_app_t *app, int s, char *err, size_t err_cap) {
    char repo[1024];
    if (app->qworkers[s].running) {
        snprintf(err, err_cap, "pane %d is still running", s + 1);
        return false;
    }
    if (!worktree_repo(app, s, repo)) return false;
    if (fly_worktree_remove(repo, app->grid_wt_paths[s], app->grid_wt_branches[s], err, err_cap) != FLY_OK) return false;
    app->grid_wt_paths[s][0] = '\0';
    app->grid_wt_branches[s][0] = '\0';
    return true;
}

static void merge_worktree(gui_app_t *app, int s) {
    char repo[1024], err[256] = "";
    if (app->qworkers[s].running) {
        snprintf(app->changes_msg, sizeof(app->changes_msg), "Pane %d is still running. Stop it before merging.", s + 1);
    } else if (worktree_repo(app, s, repo) &&
               fly_worktree_apply(repo, app->grid_wt_paths[s], app->grid_wt_branches[s], err, sizeof(err)) == FLY_OK) {
        snprintf(app->changes_msg, sizeof(app->changes_msg), "Merged pane %d", s + 1);
        refresh_workspace_changes(app);
    } else {
        snprintf(app->changes_msg, sizeof(app->changes_msg), "Merge failed: %.96s", err[0] ? err : "conflict");
    }
}

static void open_confirm(gui_app_t *app, confirm_kind_t kind, const char *title, const char *body, const char *ok) {
    app->show_confirm = true;
    app->confirm_kind = kind;
    snprintf(app->confirm_title, sizeof(app->confirm_title), "%s", title);
    snprintf(app->confirm_body, sizeof(app->confirm_body), "%s", body);
    snprintf(app->confirm_ok, sizeof(app->confirm_ok), "%s", ok);
}

/* "3 uncommitted files and 1 unmerged commit" for one pane, or for all of them when s < 0. */
static void describe_worktree_loss(const gui_app_t *app, int only, char *out, size_t cap) {
    size_t files = 0, commits = 0;
    bool known = true;
    for (int s = 0; s < 4; s++) {
        if ((only >= 0 && s != only) || !app->grid_wt_paths[s][0]) continue;
        char repo[1024];
        size_t f = 0, c = 0;
        if (!worktree_repo(app, s, repo) ||
            fly_worktree_pending(repo, app->grid_wt_paths[s], app->grid_wt_branches[s], &f, &c) != FLY_OK) {
            known = false;
        }
        files += f;
        commits += c;
    }
    if (!known) {
        snprintf(out, cap, "Couldn't check for unmerged work. Anything not merged will be lost.");
    } else if (files == 0 && commits == 0) {
        snprintf(out, cap, "Nothing unmerged was found.");
    } else {
        snprintf(out, cap, "%zu uncommitted file%s and %zu unmerged commit%s will be permanently lost.",
                 files, files == 1 ? "" : "s", commits, commits == 1 ? "" : "s");
    }
}

static void confirm_drop_worktree(gui_app_t *app, int s) {
    if (app->qworkers[s].running) {
        snprintf(app->changes_msg, sizeof(app->changes_msg), "Pane %d is still running. Stop it before dropping.", s + 1);
        return;
    }
    char title[96], body[400];
    snprintf(title, sizeof(title), "Drop pane %d's isolated copy?", s + 1);
    describe_worktree_loss(app, s, body, sizeof(body));
    app->confirm_slot = s;
    open_confirm(app, CONFIRM_DROP_WORKTREE, title, body, "Drop copy");
}

static void composer_send(gui_app_t *app, bool queue, bool checked);

static void confirm_run(gui_app_t *app) {
    app->show_confirm = false;
    char err[192] = "";
    switch (app->confirm_kind) {
        case CONFIRM_DROP_WORKTREE:
            if (drop_worktree(app, app->confirm_slot, err, sizeof(err))) {
                snprintf(app->changes_msg, sizeof(app->changes_msg), "Dropped pane %d's copy", app->confirm_slot + 1);
            } else {
                snprintf(app->changes_msg, sizeof(app->changes_msg), "Drop failed: %.96s", err[0] ? err : "git error");
            }
            break;
        case CONFIRM_CLEAN_WORKTREES: {
            int removed = 0, kept = 0;
            for (int s = 0; s < 4; s++) {
                if (!app->grid_wt_paths[s][0]) continue;
                if (drop_worktree(app, s, err, sizeof(err))) removed++;
                else kept++;
            }
            app->grid_use_worktrees = false;
            if (kept > 0) {
                snprintf(app->status_msg, sizeof(app->status_msg), "Removed %d isolated copies, kept %d (%.80s)", removed, kept, err);
            } else {
                snprintf(app->status_msg, sizeof(app->status_msg), "Removed %d isolated cop%s", removed, removed == 1 ? "y" : "ies");
            }
            break;
        }
        case CONFIRM_SEND_SECRET:
            composer_send(app, app->confirm_queue, true);
            break;
        case CONFIRM_DELETE_PROFILE:
            (void)fly_runtime_profile_delete(app->rt, app->confirm_arg);
            (void)persist_config_toml(app->rt, app->rt->provider_buf, app->rt->model_buf, app->rt->base_url_buf);
            app->cfg_name[0] = '\0';
            app->cfg_name_len = 0;
            app->cfg_name_caret = 0;
            snprintf(app->status_msg, sizeof(app->status_msg), "Deleted profile %s", app->confirm_arg);
            break;
    }
}

/* `arg` is what follows "/allow". */
static void run_allow_command(gui_app_t *app, const char *arg) {
    while (*arg == ' ') arg++;
    fly_store_t *st = app->rt->store;
    if (!st) {
        snprintf(app->status_msg, sizeof(app->status_msg), "Rules need the history database, which is not open");
        return;
    }
    if (*arg) {
        char *end = nullptr;
        bool all = strcmp(arg, "clear") == 0;
        long long id = strncmp(arg, "remove ", 7) == 0 ? strtoll(arg + 7, &end, 10) : 0;
        if (!all && (id <= 0 || *end != '\0')) {
            snprintf(app->status_msg, sizeof(app->status_msg), "Use /allow, /allow remove <id> or /allow clear");
            return;
        }
        fly_status_t rs = fly_store_allow_remove(st, all ? 0 : (int64_t)id);
        snprintf(app->status_msg, sizeof(app->status_msg), rs == FLY_OK ? "Removed. fly will ask again." : rs == FLY_ERR_NOT_FOUND ? "No such rule" : "Could not remove it");
        if (rs != FLY_OK) return;
    }
    fly_allow_rule_t *rules = nullptr;
    size_t n = 0;
    if (fly_store_allow_list(st, nullptr, &rules, &n) != FLY_OK) {
        snprintf(app->status_msg, sizeof(app->status_msg), "Could not read the rules");
        return;
    }
    fly_buf_t b;
    fly_buf_init(&b);
    (void)fly_buf_append_cstr(&b, "In `ask` mode, commands that only read (`ls`, `rg`, `git status`...) run without asking.\n\n");
    if (n == 0) (void)fly_buf_append_cstr(&b, "You have not allowed anything else. Pick **Always allow** when fly asks.");
    else (void)fly_buf_append_cstr(&b, "You also allowed these. Remove one with `/allow remove <id>`, or all with `/allow clear`.");
    fly_blocks_push(&app->blocks, FLY_BLK_PROSE, "Allowed", b.data ? b.data : "", false);
    fly_buf_free(&b);
    fly_buf_init(&b);
    for (size_t i = 0; i < n; i++) {
        for (char *p = rules[i].text; *p; p++) if (*p == '\n') *p = ' ';
        bool prefix = strcmp(rules[i].kind, "prefix") == 0, tool = strcmp(rules[i].kind, "tool") == 0;
        (void)fly_buf_append_fmt(&b, "%lld  %s%s%s\n    in %s%s\n", (long long)rules[i].id, tool ? "tool " : "", rules[i].text, prefix ? " ..." : "",
                                 rules[i].dir, rules[i].session_id[0] == '\0' ? "" : strcmp(rules[i].session_id, app->rt->session.id) == 0 ? ", this session only" : ", another session only");
    }
    if (n > 0) fly_blocks_push(&app->blocks, FLY_BLK_CODE, "rules", b.data ? b.data : "", false);
    fly_buf_free(&b);
    fly_allow_rule_array_free(rules, n);
    app->auto_scroll = true;
}

static void submit_prompt(gui_app_t *app, const char *raw) {
    if (!raw) return;
    bool keep = raw[0] != ' '; /* as in a shell, a leading space keeps the line out of saved history */
    while (*raw == ' ' || *raw == '\n' || *raw == '\r') raw++;
    if (raw[0] == '\0') return;
    history_push(&app->history, raw, app->rt->cwd, 1);
    if (keep && raw[0] != '!') (void)history_save(app, raw);

    if (raw[0] == '!') {
        const char *cmd = raw + 1;
        while (*cmd == ' ') cmd++;
        if (!cmd[0]) return;
        if (app->is_streaming || active_agent_running(app)) {
            snprintf(app->status_msg, sizeof(app->status_msg), "Busy. Ctrl+C stops it, then run your command");
            app->submit_rejected = true;
            return;
        }
        fly_buf_t aj;
        fly_buf_init(&aj);
        bool built = fly_buf_append_cstr(&aj, "{\"command\":") == FLY_OK && fly_json_write_escaped_string(&aj, cmd, strlen(cmd)) == FLY_OK &&
                     fly_buf_append_cstr(&aj, "}") == FLY_OK;
        fly_ui_block_t *sb = built ? fly_blocks_tool_start(&app->blocks, "bash", "shell", aj.data) : nullptr;
        fly_buf_free(&aj);
        free(app->shell_cmd);
        app->shell_cmd = strdup(cmd);
        if (!sb || !app->shell_cmd) return;
        app->shell_hist_id = keep ? history_save(app, raw) : 0;
        sb->collapsed = false;
        snprintf(app->shell_cwd, sizeof(app->shell_cwd), "%s", app->rt->cwd);
        fly_cancel_reset(&app->rt->agent.cancel);
        app->main_stopped = false;
        app->stream_start_ms = fly_now_ms();
        app->stream_chars = 0;
        app->is_streaming = app->shell_running = app->auto_scroll = true;
        if (pthread_create(&app->worker, nullptr, shell_worker_main, app) == 0) {
            app->worker_active = true;
        } else {
            app->is_streaming = app->shell_running = false;
            fly_block_tool_end(sb, "Couldn't start the command thread.", true);
        }
        return;
    }

    /* Built-in local GUI slash commands (instant, zero API call). */
    if (strcmp(raw, "/extend-demo") == 0) {
        fly_blocks_append_markdown(
            &app->blocks,
            "## Self-Extending `fly` at Runtime (Pure C23 + `fly rebuild`)\n\n"
            "`fly` compiles user extensions directly into its single binary using `fly.modules` and `tools/gen_manifest.c` — zero dynamic loader, zero runtime overhead.\n\n"
            "### 1. Write a C23 Module (`ext/example_hello.c`)\n"
            "```c\n"
            "#include \"fly/module.h\"\n"
            "#include <stdio.h>\n\n"
            "static fly_status_t hello_greet_exec(const fly_tool_exec_ctx_t *ctx, fly_tool_result_t *out) {\n"
            "    const fly_json_t *nm = fly_json_obj_get(ctx->args, \"name\");\n"
            "    const char *who = (nm && nm->kind == FLY_JSON_STRING) ? nm->as.string.ptr : \"world\";\n"
            "    char msg[256];\n"
            "    snprintf(msg, sizeof(msg), \"Hello, %s (from compiled-in C extension)!\", who);\n"
            "    return fly_tool_result_set_text(out, msg, false);\n"
            "}\n\n"
            "static fly_status_t hello_cmd(const char *args, void *user_ctx, fly_buf_t *out_text) {\n"
            "    (void)user_ctx;\n"
            "    return fly_buf_append_fmt(out_text, \"Hello, %s! (/hello slash command)\", (args && args[0]) ? args : \"world\");\n"
            "}\n\n"
            "static fly_status_t example_hello_init(fly_api_t *api, void **out_state) {\n"
            "    (void)out_state;\n"
            "    fly_agent_tool_t tool = {\n"
            "        .name = \"hello_greet\", .label = \"Hello Greet\",\n"
            "        .description = \"Greet someone from example_hello.\",\n"
            "        .parameters_json = \"{\\\"type\\\":\\\"object\\\",\\\"required\\\":[\\\"name\\\"],\\\"properties\\\":{\\\"name\\\":{\\\"type\\\":\\\"string\\\"}}}\",\n"
            "        .execute = hello_greet_exec,\n"
            "    };\n"
            "    fly_status_t st = api->register_tool(api, &tool);\n"
            "    if (st != FLY_OK) return st;\n"
            "    fly_command_def_t cmd = { .name = \"hello\", .description = \"Greeting command\", .handler = hello_cmd };\n"
            "    return api->register_command(api, &cmd);\n"
            "}\n\n"
            "FLY_EXPORT_MODULE(example_hello) = {\n"
            "    .abi_version = FLY_ABI_VERSION, .name = \"example-hello\", .version = \"0.1.0\",\n"
            "    .kind_flags = FLY_MOD_EXT, .priority = 100,\n"
            "    .description = \"Example compile-time user extension\",\n"
            "    .init = example_hello_init, .shutdown = nullptr,\n"
            "};\n"
            "```\n\n"
            "### 2. Register in `fly.modules`\n"
            "```text\n"
            "example_hello ext/example_hello.c\n"
            "```\n\n"
            "### 3. Rebuild & Verify (even from inside a live session!)\n"
            "```sh\n"
            "./build/fly rebuild --dry-run    # preview exact compiler command\n"
            "./build/fly rebuild              # regenerate manifest & swap in new binary\n"
            "./build/fly --list-modules       # confirms example-hello is compiled in\n"
            "make gui-test && make app        # rebuild GUI bundle with the new module\n"
            "```\n\n"
            "### 4. Ask `fly` to Extend Itself\n"
            "Try sending:\n"
            "> *\"Add a new C module in `ext/pomodoro.c` with a `/timer` command, register it in `fly.modules`, run `fly rebuild --dry-run`, then rebuild and verify with `--list-modules`.\"*"
        );
        app->auto_scroll = true;
        return;
    }
    if (strcmp(raw, "/tour") == 0) {
        tour_open(app);
        return;
    }
    if (strcmp(raw, "/tour reset") == 0) {
        app->tour_done_mask = 0u;
        app->tour_active_idx = 0u;
        fly_tour_save_progress(0u);
        tour_open(app);
        snprintf(app->status_msg, sizeof(app->status_msg), "Tour progress reset");
        return;
    }
    if (strcmp(raw, "/config") == 0 || strcmp(raw, "/settings") == 0) {
        open_config_modal(app);
        return;
    }
    if (strcmp(raw, "/help") == 0) {
        fly_blocks_append_markdown(
            &app->blocks,
            "## fly — Quick Reference\n\n"
            "Type `/` for live command autocomplete, press `Cmd+K` for the Command Palette, or run `/tour` to try ask, approve, review, rewind and commit.\n\n"
            "### Sessions & Branching\n"
            "| Command | Description |\n"
            "| --- | --- |\n"
            "| `/new` | Start a new SQLite session (or `Cmd+N`) |\n"
            "| `/fork` | Fork the active session into a new branch |\n"
            "| `/tree` | Visual pan/zoom DAG of sessions & forks |\n"
            "| `/find` | Find & highlight inside active session (`Cmd+Shift+F`) |\n"
            "| `/split` | Toggle 2×2 parallel split workspace (`Cmd+1`–`4`, `Cmd+Shift+Enter` max) |\n"
            "| `/queue <prompt>` | Queue a follow-up prompt while streaming |\n"
            "| `/stop` | Stop every running agent, including panes |\n"
            "| `!command` | Run a shell command here, without the model |\n"
            "| `/compact` | Summarize older turns to reclaim context (also if the window would overflow) |\n"
            "| `/title [name]` | Auto-summarize or rename the current session |\n"
            "| `/favorites` | Browse starred responses (newest first) |\n"
            "| `/export [md\\|html\\|json\\|docx]` | Export session stream to file |\n"
            "| `/delete-session` | Delete active session from SQLite |\n\n"
            "### Models, Providers & Appearance\n"
            "| Command | Description |\n"
            "| --- | --- |\n"
            "| `/models` | Open searchable Provider & Model Picker (or click footer model) |\n"
            "| `/providers` / `/provider <n>` | List or switch saved `[providers.<n>]` profiles |\n"
            "| `/config` | Edit profiles, live `/v1/models` pickers, MCP servers & themes |\n"
            "| `/thinking <level>` | `off` · `minimal` · `low` · `medium` · `high` · `xhigh` · `max` |\n"
            "| `/theme [system\\|dark\\|light]` | Follow OS or lock dark/light mode |\n"
            "| `/vibe [crisp\\|warm]` | Crisp (Linear) vs Warm (editorial) palette |\n"
            "| `/syntax [theme]` | High-contrast syntax theme (`auto`, `tokyo-night`, `dracula`, `github-light`, ...) |\n\n"
            "### Workspace, Tools & Visuals\n"
            "| Command | Description |\n"
            "| --- | --- |\n"
            "| `/mode [auto\\|ask\\|readonly]` | Choose whether tools run freely, ask first, or can't change files |\n"
            "| `/rewind [apply]` | Preview or restore files from the last checkpoint |\n"
            "| `/cwd [path]` | Switch session working directory (native folder dialog) |\n"
            "| `/changes` | Git staging, unstaged/staged diff, hunk revert & commit panel |\n"
            "| `/stats` | Token/cost breakdown + native model usage bar chart |\n"
            "| `/mcp [resources\\|prompts\\|reload]` | Inspect or reload JSON-RPC 2.0 MCP servers |\n"
            "| `/plan [clear]` | View or clear persistent session task checklist |\n"
            "| `/memory [search\\|set\\|del]` | Cross-session SQLite FTS5 memory store |\n"
            "| `/lsp` | Show connected LSP servers & diagnostics status |\n"
            "| `/history [clear]` | Search what you typed before, or erase it |\n"
            "| `/guardrails` | Inspect active bash/path/secret guardrail rules |\n"
            "| `/allow [remove <id>\\|clear]` | What may run without asking in `ask` mode |\n"
            "| `/templates [save <name> <text>\\|del <name>]` | Saved prompt templates; `/template <name>` inserts one |\n"
            "| `/skills` / `/trust [allow\\|deny]` | Multi-harness `SKILL.md` skills / project trust |\n"
            "| `/docs [search <q>]` | Search embedded documentation offline |\n"
            "| `/viz` `/widget` `/charts` `/graph` `/table` | Insert native GPU charts, DAG, widgets & tables |\n"
            "| `/svg` `/image` `/md` `/indic` `/diff` | Insert SVG, SQLite image, Markdown, Indic & diff demos |\n\n"
            "### Key Shortcuts\n"
            "- **Send / Queue:** `Enter` send · `Shift+Enter` newline · `Esc` dismiss/abort\n"
            "- **Like a terminal:** `Ctrl+C` stop or clear the line · `Ctrl+R` search history · `Page Up/Down` scroll · `" FLY_MOD_LABEL "+=`/`-`/`0` text size\n"
            "- **Approvals:** `" FLY_MOD_LABEL "+Enter` allow · `Esc` deny\n"
            "- **Workspace:** `Cmd+K` palette · `Cmd+F` FTS5 search · `Cmd+Shift+F` find in session · `Cmd+N` new session\n"
            "- **2×2 Split:** `Cmd+1`–`Cmd+4` switch pane · `Cmd+Shift+Enter` maximize/restore active pane\n"
            "- **Line Editing:** `Cmd+A/C/X/V` · `Ctrl+A/E` start/end · `Opt+Left/Right` word · `Ctrl+U/K/W` kill · `Ctrl+Y` yank"
        );
        app->auto_scroll = true;
        return;
    }
    if (strcmp(raw, "/md") == 0) {
        fly_blocks_push(&app->blocks, FLY_BLK_PROSE, "Assistant", fly_md_demo(), false);
        app->auto_scroll = true;
        return;
    }
    if (strcmp(raw, "/svg") == 0) {
        const char *svg = fly_svg_demo_themed(app->theme_is_light);
        fly_ui_block_t *sb = fly_blocks_push(&app->blocks, FLY_BLK_SVG, "SVG", svg, false);
        if (sb) snprintf(sb->meta, sizeof(sb->meta), "%zu bytes", strlen(svg));
        app->auto_scroll = true;
        return;
    }
    if (strcmp(raw, "/image") == 0) {
        const uint32_t sz = 256;
        uint8_t *rgba = (uint8_t *)malloc((size_t)sz * sz * 4);
        if (rgba) {
            fly_icon_render_rgba(rgba, sz);
            char sha[65] = { 0 };
            if (app->rt->store && fly_store_blob_put(app->rt->store, "image/x-rgba8", rgba, (size_t)sz * sz * 4, sha) == FLY_OK) {
                char *mime = nullptr;
                uint8_t *loaded = nullptr;
                size_t llen = 0;
                if (fly_store_blob_get(app->rt->store, sha, &mime, &loaded, &llen) == FLY_OK && loaded && llen == (size_t)sz * sz * 4) {
                    SDL_GPUTexture *tex = fly_gpu_create_image_rgba(&app->gpu, loaded, sz, sz);
                    if (tex) {
                        fly_ui_block_t *ib = fly_blocks_push_viz(&app->blocks, FLY_BLK_IMAGE, "SQLite Blob -> SDL_GPU image_quad", tex, nullptr);
                        if (ib) snprintf(ib->meta, sizeof(ib->meta), "sha256:%.12s (%u bytes)", sha, (unsigned)llen);
                        app->auto_scroll = true;
                        snprintf(app->status_msg, sizeof(app->status_msg), "Blob rendered");
                    }
                    free(mime);
                    free(loaded);
                }
            }
            free(rgba);
        }
        return;
    }
    if (strcmp(raw, "/chart") == 0) {
        const char *spec = fly_viz_chart_demo_json();
        char cerr[128] = { 0 };
        fly_viz_chart_t *vc = fly_viz_chart_parse(spec, strlen(spec), cerr, sizeof(cerr));
        if (vc) {
            persist_chart_entry(app, vc);
            fly_blocks_push_viz(&app->blocks, FLY_BLK_CHART, vc->title, vc, fly_viz_chart_free);
            snprintf(app->status_msg, sizeof(app->status_msg), "Chart rendered & persisted");
        }
        app->auto_scroll = true;
        return;
    }
    if (strcmp(raw, "/widget") == 0) {
        char werr[128] = { 0 };
        const char *spec = fly_widget_demo_json();
        fly_widget_tree_t *wt = fly_widget_parse(spec, strlen(spec), werr, sizeof(werr));
        if (wt) {
            persist_widget_entry(app, wt);
            fly_blocks_push_viz(&app->blocks, FLY_BLK_WIDGET, wt->title, wt, fly_widget_tree_free);
            snprintf(app->status_msg, sizeof(app->status_msg), "Widget persisted");
        }
        app->auto_scroll = true;
        return;
    }
    if (strcmp(raw, "/charts") == 0 || strcmp(raw, "/viz") == 0) {
        fly_blocks_push_viz(&app->blocks, FLY_BLK_CHART, "Line / Area Chart", fly_viz_make_bench_line(), fly_viz_chart_free);
        fly_blocks_push_viz(&app->blocks, FLY_BLK_CHART, "Grouped Bar Chart", fly_viz_make_bench_bar(), fly_viz_chart_free);
        fly_blocks_push_viz(&app->blocks, FLY_BLK_CHART, "Scatter Plot", fly_viz_make_scatter(), fly_viz_chart_free);
        static const float sp_vals[] = { 12, 18, 15, 24, 29, 22, 31, 35, 33, 42 };
        fly_blocks_push_viz(&app->blocks, FLY_BLK_CHART, "Sparkline — Token/s Trend",
                            fly_viz_make_sparkline("Token/s Trend", sp_vals, 10, (fly_rgba_t){ 0.44f, 0.86f, 0.66f, 1.0f }, "tok/s"),
                            fly_viz_chart_free);
        fly_blocks_push_viz(&app->blocks, FLY_BLK_CHART, "Flamegraph", fly_viz_make_flamegraph(), fly_viz_chart_free);
        if (strcmp(raw, "/viz") == 0) {
            fly_blocks_push_viz(&app->blocks, FLY_BLK_GRAPH, "Architecture DAG", fly_viz_make_arch_graph(), fly_viz_graph_free);
            fly_blocks_push_viz(&app->blocks, FLY_BLK_TABLE, "Benchmark Table", fly_viz_make_bench_table(), fly_viz_table_free);
        }
        app->auto_scroll = true;
        return;
    }
    if (strcmp(raw, "/graph") == 0) {
        fly_blocks_push_viz(&app->blocks, FLY_BLK_GRAPH, "Architecture DAG", fly_viz_make_arch_graph(), fly_viz_graph_free);
        app->auto_scroll = true;
        return;
    }
    if (strcmp(raw, "/table") == 0) {
        fly_blocks_push_viz(&app->blocks, FLY_BLK_TABLE, "Benchmark Table", fly_viz_make_bench_table(), fly_viz_table_free);
        app->auto_scroll = true;
        return;
    }
    if (strcmp(raw, "/docs") == 0 || strncmp(raw, "/docs ", 6) == 0) {
        const char *arg = (strcmp(raw, "/docs") == 0) ? "" : (raw + 6);
        while (*arg == ' ') arg++;
        fly_buf_t b;
        fly_buf_init(&b);
        if (arg[0] == '\0') {
            fly_docs_format_list(&b);
            fly_blocks_append_markdown(&app->blocks, b.data ? b.data : "");
        } else if (strncmp(arg, "search ", 7) == 0) {
            fly_docs_format_search(arg + 7, 5, &b);
            fly_blocks_append_markdown(&app->blocks, b.data ? b.data : "");
        } else {
            const fly_doc_entry_t *doc = fly_docs_find(arg);
            if (doc) {
                size_t len = strlen(doc->name);
                bool is_hdr = (len > 2 && strcmp(doc->name + len - 2, ".h") == 0);
                if (is_hdr) {
                    fly_ui_block_t *cb = fly_blocks_push(&app->blocks, FLY_BLK_CODE, "c", doc->text, false);
                    if (cb) snprintf(cb->meta, sizeof(cb->meta), "%s", doc->name);
                } else {
                    fly_blocks_append_markdown(&app->blocks, doc->text);
                }
            } else {
                fly_docs_format_search(arg, 5, &b);
                fly_blocks_append_markdown(&app->blocks, b.data ? b.data : "");
            }
        }
        fly_buf_free(&b);
        app->show_favorites = false;
        app->auto_scroll = true;
        return;
    }
    if (strcmp(raw, "/favorites") == 0 || strcmp(raw, "/favs") == 0) {
        refresh_favorites(app);
        app->show_favorites = true;
        app->auto_scroll = false;
        Clay_ScrollContainerData sc = Clay_GetScrollContainerData(CLAY_ID("Stream"));
        if (sc.found && sc.scrollPosition) sc.scrollPosition->y = 0.0f;
        snprintf(app->status_msg, sizeof(app->status_msg), "%zu favorites", app->favorite_count);
        return;
    }
    if (strcmp(raw, "/export") == 0 || strncmp(raw, "/export ", 8) == 0) {
        const char *args = (strcmp(raw, "/export") == 0) ? "" : (raw + 8);
        while (*args == ' ') args++;
        char fmt_str[32] = "markdown";
        char out_path[1088] = { 0 };
        if (args[0] != '\0') {
            const char *sp = strchr(args, ' ');
            if (sp) {
                size_t fl = (size_t)(sp - args);
                if (fl >= sizeof(fmt_str)) fl = sizeof(fmt_str) - 1;
                memcpy(fmt_str, args, fl);
                fmt_str[fl] = '\0';
                while (*sp == ' ') sp++;
                if (sp[0]) typed_path(app, sp, out_path, sizeof(out_path));
            } else {
                snprintf(fmt_str, sizeof(fmt_str), "%s", args);
            }
        }
        fly_export_fmt_t fmt;
        if (!fly_export_parse_fmt(fmt_str, &fmt)) {
            fly_blocks_push(&app->blocks, FLY_BLK_ERROR, "Export",
                            "Usage: /export [markdown|html|json|docx] [optional_path]", false);
            app->auto_scroll = true;
            return;
        }
        /* Without an explicit path, open the interactive Export dialog (directory picker + rename). */
        if (out_path[0] == '\0') {
            open_export_modal(app, fmt);
            return;
        }
        fly_export_meta_t meta = {
            .session_id = app->rt->session.id,
            .session_name = app->rt->session.name,
            .provider = app->rt->provider_buf,
            .model = app->rt->model_buf,
        };
        size_t bytes = 0;
        char eerr[256] = { 0 };
        if (fly_export_write_file(&app->blocks, &meta, fmt, out_path, &bytes, eerr, sizeof(eerr))) {
            char parent[1088];
            snprintf(parent, sizeof(parent), "%s", out_path);
            char *sl = strrchr(parent, '/');
            if (sl) { if (sl == parent) sl[1] = '\0'; else *sl = '\0'; (void)fly_export_save_last_dir(parent); }
            char msg[1280];
            snprintf(msg, sizeof(msg), "Exported **%s** (%zu bytes) to:\n`%s`",
                     fly_export_fmt_name(fmt), bytes, out_path);
            fly_blocks_push(&app->blocks, FLY_BLK_PROSE, "Export", msg, false);
            snprintf(app->status_msg, sizeof(app->status_msg), "Exported %s (%zu B)", fly_export_fmt_ext(fmt), bytes);
        } else {
            fly_blocks_push(&app->blocks, FLY_BLK_ERROR, "Export Failed", eerr[0] ? eerr : "Unknown error", false);
            snprintf(app->status_msg, sizeof(app->status_msg), "Export failed");
        }
        app->auto_scroll = true;
        return;
    }
    if (strcmp(raw, "/clear") == 0) {
        clear_stream_view(app);
        return;
    }
    if (strcmp(raw, "/new") == 0) {
        if (app->remote_conn != nullptr) {
            start_remote_op(app, 5, nullptr, nullptr, false);
            return;
        }
        bg_detach_current(app);
        if (fly_runtime_new_session(app->rt, nullptr, nullptr) == FLY_OK) {
            clear_blocks_with_textures(app);
            update_window_title(app);
            refresh_sessions(app);
            snprintf(app->status_msg, sizeof(app->status_msg), "New session %.12s", app->rt->session.id);
        } else {
            (void)bg_reattach_current(app);
        }
        return;
    }
    if (strcmp(raw, "/title") == 0 || strncmp(raw, "/title ", 7) == 0) {
        const char *arg = (strcmp(raw, "/title") == 0) ? "" : (raw + 7);
        while (*arg == ' ') arg++;
        if (arg[0] != '\0') {
            char clean[128] = { 0 };
            if (fly_title_sanitize(arg, clean, sizeof(clean)) == FLY_OK &&
                fly_store_session_set_name(app->rt->store, app->rt->session.id, clean) == FLY_OK) {
                snprintf(app->rt->session.name, sizeof(app->rt->session.name), "%s", clean);
                update_window_title(app);
                refresh_sessions(app);
                snprintf(app->status_msg, sizeof(app->status_msg), "Title: %.80s", clean);
            } else {
                fly_blocks_push(&app->blocks, FLY_BLK_ERROR, "Title", "Could not set session title.", false);
            }
        } else {
            if (maybe_start_title_job(app, true)) {
                snprintf(app->status_msg, sizeof(app->status_msg), "Summarizing session title...");
            } else {
                fly_blocks_push(&app->blocks, FLY_BLK_PROSE, "Title",
                                "Need at least one prompt and a configured LLM provider/key (or pass `/title My Name`).", false);
            }
        }
        app->auto_scroll = true;
        return;
    }
    if (strcmp(raw, "/indic") == 0) {
        char buf[2048];
        snprintf(buf, sizeof(buf),
                 "%s\n%s\n%s\n%s\n%s\n%s\n%s\n%s\n%s",
                 k_kannada_sample, k_devanagari_sample, k_tamil_sample,
                 k_telugu_sample, k_malayalam_sample, k_bengali_sample,
                 k_gujarati_sample, k_gurmukhi_sample, k_odia_sample);
        fly_blocks_push(&app->blocks, FLY_BLK_PROSE, "Indic Script Showcase (HarfBuzz + FreeType)", buf, false);
        app->auto_scroll = true;
        return;
    }
    if (strcmp(raw, "/diff") == 0) {
        fly_ui_block_t *db = fly_blocks_push(&app->blocks, FLY_BLK_DIFF, "src/modes/runtime.c", k_sample_diff, false);
        if (db) snprintf(db->meta, sizeof(db->meta), "+8 -2 lines");
        app->auto_scroll = true;
        return;
    }
    if (strncmp(raw, "/model ", 7) == 0) {
        char prov[128] = { 0 }, mod[256] = { 0 };
        if (sscanf(raw + 7, "%127s %255s", prov, mod) == 2) {
            (void)fly_runtime_set_model(app->rt, prov, mod);
            snprintf(app->status_msg, sizeof(app->status_msg), "Model: %s / %s", prov, mod);
        }
        return;
    }
    if (strncmp(raw, "/thinking ", 10) == 0) {
        if (fly_runtime_set_thinking(app->rt, raw + 10) == FLY_OK) {
            snprintf(app->status_msg, sizeof(app->status_msg), "Thinking: %s", raw + 10);
        }
        return;
    }
    if (strcmp(raw, "/theme") == 0 || strncmp(raw, "/theme ", 7) == 0) {
        const char *arg = (strcmp(raw, "/theme") == 0) ? "" : (raw + 7);
        while (*arg == ' ') arg++;
        if (arg[0] == '\0') {
            app->theme_mode = (app->theme_mode + 1) % 3;
        } else {
            app->theme_mode = parse_theme_mode(arg);
        }
        resolve_theme(app);
        snprintf(g_theme_save_str, sizeof(g_theme_save_str), "%s", theme_mode_name(app->theme_mode));
        snprintf(g_style_save_str, sizeof(g_style_save_str), "%s", style_vibe_name(app->style_vibe));
        (void)persist_config_toml(app->rt, app->rt->provider_buf, app->rt->model_buf, app->rt->base_url_buf);
        snprintf(app->status_msg, sizeof(app->status_msg), "Theme: %s", theme_mode_name(app->theme_mode));
        return;
    }
    if (strcmp(raw, "/providers") == 0) {
        fly_buf_t pb;
        fly_buf_init(&pb);
        if (app->rt->profile_count == 0) {
            (void)fly_buf_append_fmt(&pb,
                "Active: **%s** (`%s`)\n\nNo saved provider profiles yet. Open `/config` to add multiple providers (Anthropic, OpenAI, OpenRouter, Ollama, LM Studio, Gemini, etc.).",
                app->rt->provider_buf, app->rt->model_buf);
        } else {
            (void)fly_buf_append_fmt(&pb, "Saved providers (%zu):\n\n", app->rt->profile_count);
            for (size_t i = 0; i < app->rt->profile_count; i++) {
                const fly_provider_profile_t *p = &app->rt->profiles[i];
                bool act = (strcmp(app->rt->active_profile, p->name) == 0);
                (void)fly_buf_append_fmt(&pb, "- %s**%s** (`%s`, model `%s`, key: %s)%s%s\n",
                    act ? "[active] " : "", p->name, p->api, p->model[0] ? p->model : "default",
                    p->has_key ? "set" : "none",
                    p->base_url[0] ? " · `" : "", p->base_url[0] ? p->base_url : "");
                if (p->base_url[0]) (void)fly_buf_append_ch(&pb, '`');
            }
            (void)fly_buf_append_cstr(&pb, "\nSwitch with `/provider <name>`, or add/edit in `/config`.");
        }
        fly_blocks_push(&app->blocks, FLY_BLK_PROSE, "Providers", pb.data ? pb.data : "", false);
        fly_buf_free(&pb);
        app->auto_scroll = true;
        return;
    }
    if (strncmp(raw, "/provider ", 10) == 0) {
        const char *pn = raw + 10;
        while (*pn == ' ') pn++;
        if (fly_runtime_profile_use(app->rt, pn) == FLY_OK) {
            snprintf(g_theme_save_str, sizeof(g_theme_save_str), "%s", theme_mode_name(app->theme_mode));
            snprintf(g_style_save_str, sizeof(g_style_save_str), "%s", style_vibe_name(app->style_vibe));
            (void)persist_config_toml(app->rt, app->rt->provider_buf, app->rt->model_buf, app->rt->base_url_buf);
            snprintf(app->status_msg, sizeof(app->status_msg), "Provider: %s", app->rt->active_profile);
        } else {
            snprintf(app->status_msg, sizeof(app->status_msg), "Unknown provider: %s", pn);
        }
        return;
    }
    if (strcmp(raw, "/models") == 0) {
        open_models_overlay(app, true);
        return;
    }
    if (strcmp(raw, "/changes") == 0 || strcmp(raw, "/diff-ws") == 0) {
        app->show_drawer = true;
        app->drawer_mode = 2;
        refresh_workspace_changes(app);
        snprintf(app->status_msg, sizeof(app->status_msg), "%s", app->changes_msg);
        return;
    }
    if (strncmp(raw, "/queue ", 7) == 0) {
        const char *qp = raw + 7;
        while (*qp == ' ') qp++;
        if (qp[0]) {
            if (app->is_streaming) {
                if (prompt_queue_push(app, qp)) {
                    snprintf(app->status_msg, sizeof(app->status_msg), "Queued (%zu)", app->prompt_queue_len);
                } else {
                    snprintf(app->status_msg, sizeof(app->status_msg), "Queue full");
                }
            } else {
                launch_single_prompt(app, qp);
            }
        }
        return;
    }
    if (strcmp(raw, "/mcp reload") == 0) {
        size_t conn = 0;
        fly_status_t rs = fly_runtime_mcp_reload(app->rt, &conn);
        if (rs == FLY_OK) {
            snprintf(app->status_msg, sizeof(app->status_msg), "MCP reloaded (%zu connected)", conn);
            fly_blocks_push(&app->blocks, FLY_BLK_PROSE, "MCP", app->status_msg, false);
        } else {
            fly_blocks_push(&app->blocks, FLY_BLK_ERROR, "MCP", "Reload blocked (check /trust allow).", false);
        }
        app->auto_scroll = true;
        return;
    }
    if (strncmp(raw, "/mcp resources", 14) == 0) {
        const char *target = raw + 14;
        while (*target == ' ') target++;
        fly_buf_t mb; fly_buf_init(&mb);
        bool any = false;
        for (size_t i = 0; i < app->rt->mcp_servers_len; i++) {
            fly_mcp_server_t *ms = app->rt->mcp_servers[i];
            if (target[0] && strcmp(fly_mcp_server_name(ms), target) != 0) continue;
            fly_buf_t rj; fly_buf_init(&rj);
            if (fly_mcp_server_list_resources(ms, &rj) == FLY_OK && rj.data) {
                (void)fly_buf_append_fmt(&mb, "### %s resources\n```json\n%s\n```\n\n", fly_mcp_server_name(ms), rj.data);
                any = true;
            }
            fly_buf_free(&rj);
        }
        fly_blocks_push(&app->blocks, FLY_BLK_PROSE, "MCP Resources",
                        any && mb.data ? mb.data : "No MCP resources available.", false);
        fly_buf_free(&mb);
        app->auto_scroll = true;
        return;
    }
    if (strncmp(raw, "/mcp read ", 10) == 0) {
        const char *arg = raw + 10;
        while (*arg == ' ') arg++;
        const char *sp = strchr(arg, ' ');
        if (!sp || !sp[1]) {
            fly_blocks_push(&app->blocks, FLY_BLK_ERROR, "MCP", "Usage: `/mcp read <server> <uri>`", false);
        } else {
            char sname[64];
            size_t sl = (size_t)(sp - arg);
            if (sl >= sizeof(sname)) sl = sizeof(sname) - 1;
            memcpy(sname, arg, sl); sname[sl] = '\0';
            const char *uri = sp + 1;
            while (*uri == ' ') uri++;
            bool ok = false;
            for (size_t i = 0; i < app->rt->mcp_servers_len; i++) {
                fly_mcp_server_t *ms = app->rt->mcp_servers[i];
                if (strcmp(fly_mcp_server_name(ms), sname) != 0) continue;
                fly_buf_t rj; fly_buf_init(&rj);
                if (fly_mcp_server_read_resource(ms, uri, &rj) == FLY_OK && rj.data) {
                    fly_blocks_push(&app->blocks, FLY_BLK_CODE, uri, rj.data, false);
                    ok = true;
                }
                fly_buf_free(&rj);
                break;
            }
            if (!ok) fly_blocks_push(&app->blocks, FLY_BLK_ERROR, "MCP", "Failed to read resource (check server name and URI).", false);
        }
        app->auto_scroll = true;
        return;
    }
    if (strncmp(raw, "/mcp prompts", 12) == 0) {
        const char *target = raw + 12;
        while (*target == ' ') target++;
        fly_buf_t mb; fly_buf_init(&mb);
        bool any = false;
        for (size_t i = 0; i < app->rt->mcp_servers_len; i++) {
            fly_mcp_server_t *ms = app->rt->mcp_servers[i];
            if (target[0] && strcmp(fly_mcp_server_name(ms), target) != 0) continue;
            fly_buf_t rj; fly_buf_init(&rj);
            if (fly_mcp_server_list_prompts(ms, &rj) == FLY_OK && rj.data) {
                (void)fly_buf_append_fmt(&mb, "### %s prompts\n```json\n%s\n```\n\n", fly_mcp_server_name(ms), rj.data);
                any = true;
            }
            fly_buf_free(&rj);
        }
        fly_blocks_push(&app->blocks, FLY_BLK_PROSE, "MCP Prompts",
                        any && mb.data ? mb.data : "No MCP prompts available.", false);
        fly_buf_free(&mb);
        app->auto_scroll = true;
        return;
    }
    if (strcmp(raw, "/remote") == 0) {
        app->show_drawer = true;
        app->drawer_mode = 3;
        app->cfg_tab = 4;
        app->focus = FOCUS_CFG_REM_NAME;
        input_sel_clear(app);
        return;
    }
    if (strcmp(raw, "/trace") == 0 || strncmp(raw, "/trace ", 7) == 0) {
        const char *arg = (strlen(raw) > 7) ? (raw + 7) : "";
        while (*arg == ' ') arg++;
        if (strncmp(arg, "export", 6) == 0 && (arg[6] == '\0' || arg[6] == ' ')) {
            const char *p = arg + 6;
            while (*p == ' ') p++;
            char path[1024];
            if (*p) snprintf(path, sizeof(path), "%s", p);
            else {
                const char *home = getenv("HOME");
                snprintf(path, sizeof(path), "%s/.fly/traces_export.jsonl", (home && home[0]) ? home : ".");
            }
            fly_buf_t out;
            fly_buf_init(&out);
            const char *sid = (app->rt && app->rt->session.id[0]) ? app->rt->session.id : nullptr;
            if (app->rt && app->rt->store && fly_store_trace_export_jsonl(app->rt->store, sid, 200u, &out) == FLY_OK) {
                FILE *fp = fopen(path, "wb");
                if (fp) {
                    if (out.len > 0) fwrite(out.data, 1, out.len, fp);
                    fclose(fp);
                    char msg[1120];
                    snprintf(msg, sizeof(msg), "Exported traces (%zu bytes) to `%s`.", out.len, path);
                    fly_blocks_push(&app->blocks, FLY_BLK_PROSE, "Trace Export", msg, false);
                } else {
                    fly_blocks_push(&app->blocks, FLY_BLK_ERROR, "Trace Export", "Failed to open output file.", false);
                }
            } else {
                fly_blocks_push(&app->blocks, FLY_BLK_ERROR, "Trace Export", "No persisted trace store available.", false);
            }
            fly_buf_free(&out);
        } else {
            fly_trace_turn_record_t *items = nullptr;
            size_t n = 0;
            const char *sid = (strcmp(arg, "all") == 0) ? nullptr : (app->rt ? app->rt->session.id : nullptr);
            if (app->rt && app->rt->store) (void)fly_store_trace_list(app->rt->store, sid, 100u, &items, &n);
            uint64_t sum_ttft = 0, sum_in = 0, sum_cr = 0, sum_out = 0;
            uint32_t errs = 0, drops = 0, ph_changes = 0;
            char last_ph[65] = "";
            for (size_t i = n; i > 0; --i) {
                const fly_trace_turn_record_t *r = &items[i - 1u];
                sum_ttft += r->ttft_us; sum_in += r->in_tokens; sum_cr += r->cache_read; sum_out += r->out_tokens;
                errs += r->error_count; drops += r->dropped_spans;
                if (r->prompt_hash[0]) {
                    if (last_ph[0] && strcmp(last_ph, r->prompt_hash) != 0) ph_changes++;
                    snprintf(last_ph, sizeof(last_ph), "%s", r->prompt_hash);
                }
            }
            uint64_t denom = sum_in + sum_cr;
            double cache_pct = denom > 0 ? (100.0 * (double)sum_cr / (double)denom) : 0.0;
            char md[512];
            snprintf(md, sizeof(md),
                     "**Trace summary** (%s · %zu turn%s)\n\n"
                     "- Avg TTFT: **%.0f ms**\n"
                     "- Tokens: in=%llu · cache_read=%llu (**%.1f%%**) · out=%llu\n"
                     "- Prompt hash changes: **%u**\n"
                     "- Errors/blocked: **%u** · Dropped spans: **%u**\n\n"
                     "Use `/trace all`, `/trace export [path]`, or `fly trace export`.",
                     sid ? "this session" : "all sessions", n, n == 1 ? "" : "s",
                     n > 0 ? (double)sum_ttft / (double)n / 1000.0 : 0.0,
                     (unsigned long long)sum_in, (unsigned long long)sum_cr, cache_pct, (unsigned long long)sum_out,
                     ph_changes, errs, drops);
            fly_blocks_append_markdown(&app->blocks, md);
            free(items);
        }
        app->auto_scroll = true;
        return;
    }
    if (strcmp(raw, "/mcp") == 0) {
        fly_buf_t mb;
        fly_buf_init(&mb);
        if (app->rt->mcp_servers_len == 0) {
            (void)fly_buf_append_cstr(
                &mb,
                "No MCP servers connected.\n\n"
                "Add servers in `/config` or `~/.fly/config.toml`:\n"
                "```toml\n"
                "[mcp]\n"
                "commands = [\"demo=python3 my_mcp_server.py\"]\n"
                "```\n"
            );
        } else {
            (void)fly_buf_append_fmt(&mb, "Connected MCP servers (%zu):\n\n", app->rt->mcp_servers_len);
            for (size_t i = 0; i < app->rt->mcp_servers_len; i++) {
                const fly_mcp_server_t *ms = app->rt->mcp_servers[i];
                size_t tc = fly_mcp_server_tool_count(ms);
                (void)fly_buf_append_fmt(&mb, "- **%s** (protocol `%s`, %zu tools)\n",
                                         fly_mcp_server_name(ms), fly_mcp_server_protocol(ms), tc);
                for (size_t ti = 0; ti < tc; ti++) {
                    const char *tn = fly_mcp_server_tool_name(ms, ti);
                    if (tn) (void)fly_buf_append_fmt(&mb, "  - `%s`\n", tn);
                }
            }
            (void)fly_buf_append_cstr(&mb, "\nCommands: `/mcp resources`, `/mcp read <server> <uri>`, `/mcp prompts`, `/mcp reload`.");
        }
        fly_blocks_push(&app->blocks, FLY_BLK_PROSE, "MCP", mb.data ? mb.data : "", false);
        fly_buf_free(&mb);
        app->auto_scroll = true;
        return;
    }
    if (strcmp(raw, "/skills") == 0) {
        fly_buf_t sb;
        fly_buf_init(&sb);
        fly_skill_entry_t *skills = calloc(128, sizeof(*skills));
        size_t found = skills ? fly_runtime_discover_skills(app->rt, skills, 128) : 0;
        for (size_t i = 0; i < found; i++) {
            (void)fly_buf_append_fmt(&sb, "- **%s** `[%s/%s]` — `%s`\n",
                                     skills[i].name, skills[i].harness, skills[i].scope, skills[i].path);
        }
        free(skills);
        if (found == 0) {
            (void)fly_buf_append_cstr(&sb,
                "No `SKILL.md` skills found.\n\n"
                "Scanned `~/.{fly,claude,codex,opencode,agents}/skills/` and `<project>/.{fly,claude,codex,opencode,agents}/skills/`.");
        }
        fly_blocks_push(&app->blocks, FLY_BLK_PROSE, "Skills", sb.data ? sb.data : "", false);
        fly_buf_free(&sb);
        app->auto_scroll = true;
        return;
    }
    if (strcmp(raw, "/plan") == 0 || strncmp(raw, "/plan ", 6) == 0) {
        const char *arg = (raw[5] == ' ') ? raw + 6 : "";
        while (*arg == ' ') arg++;
        fly_buf_t pb;
        fly_buf_init(&pb);
        if (strcmp(arg, "clear") == 0) {
            if (app->rt->store) (void)fly_store_plan_clear(app->rt->store, app->rt->session.id);
            fly_runtime_rebuild_system_prompt(app->rt);
            (void)fly_buf_append_cstr(&pb, "Active session plan cleared.");
        } else {
            fly_plan_item_t *list = nullptr;
            size_t count = 0;
            if (app->rt->store) (void)fly_store_plan_list(app->rt->store, app->rt->session.id, &list, &count);
            if (count == 0) {
                (void)fly_buf_append_cstr(&pb, "No active plan items for this session.\n\nThe agent can maintain one via the `plan` tool.");
            } else {
                (void)fly_buf_append_cstr(&pb, "## Active Plan\n\n");
                for (size_t i = 0; i < count; i++) {
                    const char *mark = strcmp(list[i].status, "done") == 0 ? "[x]"
                                     : strcmp(list[i].status, "in_progress") == 0 ? "[-]" : "[ ]";
                    (void)fly_buf_append_fmt(&pb, "- %s **%s** (`%s`)\n", mark, list[i].title, list[i].status);
                }
            }
            free(list);
        }
        fly_blocks_push(&app->blocks, FLY_BLK_PROSE, "Plan", pb.data ? pb.data : "", false);
        fly_buf_free(&pb);
        app->auto_scroll = true;
        return;
    }
    if (strcmp(raw, "/memory") == 0 || strncmp(raw, "/memory ", 8) == 0) {
        const char *arg = (raw[7] == ' ') ? raw + 8 : "";
        while (*arg == ' ') arg++;
        fly_buf_t mb;
        fly_buf_init(&mb);
        char mscope_buf[96];
        const char *scope = fly_runtime_memory_scope(app->rt, mscope_buf, sizeof(mscope_buf));
        if (strncmp(arg, "set ", 4) == 0 && app->rt->store) {
            const char *rest = arg + 4;
            while (*rest == ' ') rest++;
            const char *sp = strchr(rest, ' ');
            if (sp && sp > rest) {
                char key[128];
                size_t kl = (size_t)(sp - rest);
                if (kl >= sizeof(key)) kl = sizeof(key) - 1;
                memcpy(key, rest, kl);
                key[kl] = '\0';
                const char *val = sp + 1;
                while (*val == ' ') val++;
                char *vcopy = fly_heap_strdup(val);
                if (vcopy && fly_toml_get_bool(&app->rt->config, "guardrails.redact_secrets", true)) {
                    (void)fly_guardrails_redact_secrets(vcopy, strlen(vcopy));
                }
                if (vcopy && val[0] && fly_store_memory_set(app->rt->store, scope, key, vcopy) == FLY_OK) {
                    fly_runtime_rebuild_system_prompt(app->rt);
                    (void)fly_buf_append_fmt(&mb, "Saved memory **%s**.", key);
                } else {
                    (void)fly_buf_append_cstr(&mb, "Usage: `/memory set <key> <value>`");
                }
                free(vcopy);
            } else {
                (void)fly_buf_append_cstr(&mb, "Usage: `/memory set <key> <value>`");
            }
        } else if (strncmp(arg, "del ", 4) == 0 && app->rt->store) {
            const char *key = arg + 4;
            while (*key == ' ') key++;
            (void)fly_store_memory_del(app->rt->store, scope, key);
            (void)fly_store_memory_del(app->rt->store, "global", key);
            fly_runtime_rebuild_system_prompt(app->rt);
            (void)fly_buf_append_fmt(&mb, "Deleted memory **%s**.", key);
        } else {
            fly_memory_record_t *list = nullptr;
            size_t count = 0;
            if (app->rt->store) {
                if (strncmp(arg, "search ", 7) == 0) {
                    const char *q = arg + 7;
                    while (*q == ' ') q++;
                    (void)fly_store_memory_search(app->rt->store, q, 24, &list, &count);
                } else {
                    (void)fly_store_memory_list(app->rt->store, scope, 24, &list, &count);
                }
            }
            if (count == 0) {
                (void)fly_buf_append_cstr(&mb, "No matching memories.\n\nUse `/memory set <key> <value>`, `/memory search <query>`, or `/memory del <key>`.");
            } else {
                (void)fly_buf_append_cstr(&mb, "## Memories\n\n");
                for (size_t i = 0; i < count; i++) {
                    (void)fly_buf_append_fmt(&mb, "- **%s** (`%s`): %s\n",
                                             list[i].key,
                                             strcmp(list[i].scope, "global") == 0 ? "global"
                                             : strncmp(list[i].scope, "ws:", 3) == 0 ? "workspace" : "project",
                                             list[i].content ? list[i].content : "");
                }
            }
            fly_memory_record_array_free(list, count);
        }
        fly_blocks_push(&app->blocks, FLY_BLK_PROSE, "Memory", mb.data ? mb.data : "", false);
        fly_buf_free(&mb);
        app->auto_scroll = true;
        return;
    }
    if (strcmp(raw, "/lsp") == 0) {
        fly_buf_t lb;
        fly_buf_init(&lb);
        if (app->rt->lsp_servers_len == 0) {
            (void)fly_buf_append_cstr(&lb,
                "No LSP servers connected.\n\nConfigure `[lsp]` in `~/.fly/config.toml`:\n```toml\n[lsp]\ncommands = [\"c=clangd\", \"py=pyright-langserver --stdio\"]\n```");
        } else {
            (void)fly_buf_append_cstr(&lb, "## Connected LSP Servers\n\n");
            for (size_t i = 0; i < app->rt->lsp_servers_len; i++) {
                (void)fly_buf_append_fmt(&lb, "- **%s** — `%s`\n",
                                         fly_lsp_server_name(app->rt->lsp_servers[i]),
                                         fly_lsp_server_info(app->rt->lsp_servers[i]));
            }
        }
        fly_blocks_push(&app->blocks, FLY_BLK_PROSE, "LSP", lb.data ? lb.data : "", false);
        fly_buf_free(&lb);
        app->auto_scroll = true;
        return;
    }
    if (strcmp(raw, "/guardrails") == 0) {
        fly_buf_t gb;
        fly_buf_init(&gb);
        fly_guardrails_describe(&app->rt->config, &gb);
        fly_blocks_push(&app->blocks, FLY_BLK_PROSE, "Guardrails", gb.data ? gb.data : "", false);
        fly_buf_free(&gb);
        app->auto_scroll = true;
        return;
    }
    if (strcmp(raw, "/allow") == 0 || strncmp(raw, "/allow ", 7) == 0) {
        run_allow_command(app, raw + 6);
        return;
    }
    if (strcmp(raw, "/templates") == 0) {
        fly_buf_t tb;
        fly_buf_init(&tb);
        fly_template_record_t *items = nullptr;
        size_t n = 0;
        if (app->rt->store == nullptr || fly_store_template_list(app->rt->store, &items, &n) != FLY_OK) {
            (void)fly_buf_append_cstr(&tb, "Templates need the history database, which is not open.");
        } else if (n == 0) {
            (void)fly_buf_append_cstr(&tb, "No templates yet.\n\nSave one with `/template save <name> <text>` (the text can continue on the next line), put one in the composer with `/template <name>`, or remove one with `/template del <name>`.");
        } else {
            (void)fly_buf_append_cstr(&tb, "Click a name in the sidebar's Control tab, or use `/template <name>`.\n\n");
            for (size_t i = 0; i < n; i++) {
                char first[96];
                size_t fl = items[i].body ? strcspn(items[i].body, "\n") : 0;
                if (fl >= sizeof(first)) fl = sizeof(first) - 1;
                memcpy(first, items[i].body ? items[i].body : "", fl);
                first[fl] = '\0';
                (void)fly_buf_append_fmt(&tb, "- **%s** — %s%s\n", items[i].name, first, items[i].body && strcspn(items[i].body, "\n") > fl ? "..." : "");
            }
            (void)fly_buf_append_cstr(&tb, "\nRemove one with `/template del <name>`.");
        }
        fly_template_array_free(items, n);
        fly_blocks_push(&app->blocks, FLY_BLK_PROSE, "Prompt templates", tb.data ? tb.data : "", false);
        fly_buf_free(&tb);
        app->auto_scroll = true;
        return;
    }
    if (strncmp(raw, "/template ", 10) == 0 || strncmp(raw, "/t ", 3) == 0) {
        const char *arg = raw + (raw[2] == ' ' ? 3 : 10);
        while (*arg == ' ') arg++;
        if (app->rt->store == nullptr) {
            snprintf(app->status_msg, sizeof(app->status_msg), "Templates need the history database, which is not open");
            return;
        }
        const char *name = arg;
        bool save = strncmp(arg, "save ", 5) == 0, del = strncmp(arg, "del ", 4) == 0;
        if (save) name += 5;
        else if (del) name += 4;
        while (*name == ' ') name++;
        const char *end = name;
        while (*end != '\0' && *end != ' ' && *end != '\t' && *end != '\n' && *end != '\r') end++;
        char nbuf[128];
        size_t nl = (size_t)(end - name);
        if (nl == 0 || nl >= sizeof(nbuf)) {
            snprintf(app->status_msg, sizeof(app->status_msg), "Use /template save <name> <text>, /template <name> or /template del <name>");
            return;
        }
        memcpy(nbuf, name, nl);
        nbuf[nl] = '\0';
        app->control_key_cwd[0] = '\0'; /* the Control tab list is cached */
        if (save) {
            const char *body = end;
            while (*body == ' ' || *body == '\t' || *body == '\n' || *body == '\r') body++;
            fly_status_t rs = *body != '\0' ? fly_store_template_add(app->rt->store, nbuf, body) : FLY_ERR_INVALID_ARG;
            snprintf(app->status_msg, sizeof(app->status_msg), "%s", rs == FLY_OK ? "Template saved" : rs == FLY_ERR_INVALID_ARG ? "Not saved: one-word name and text, with no secrets" : "Could not save the template");
        } else if (del) {
            fly_status_t rs = fly_store_template_del(app->rt->store, nbuf);
            snprintf(app->status_msg, sizeof(app->status_msg), "%s", rs == FLY_OK ? "Template removed" : rs == FLY_ERR_NOT_FOUND ? "No such template" : "Could not remove it");
        } else {
            char *body = nullptr;
            if (fly_store_template_get(app->rt->store, nbuf, &body) == FLY_OK && body != nullptr) {
                template_insert(app, nbuf, body);
                app->submit_rejected = true; /* composer_send would clear the inserted text */
                free(body);
            } else {
                snprintf(app->status_msg, sizeof(app->status_msg), "No template %s — see /templates", nbuf);
            }
        }
        return;
    }
    if (strcmp(raw, "/trust") == 0 || strncmp(raw, "/trust ", 7) == 0) {
        const char *arg = (raw[6] == ' ') ? raw + 7 : "";
        while (*arg == ' ') arg++;
        const char *tkey = fly_runtime_trust_key(app->rt);
        if (arg[0] && (strcmp(arg, "allow") == 0 || strcmp(arg, "deny") == 0)) {
            if (app->rt->store) (void)fly_store_trust_set(app->rt->store, tkey, arg);
            snprintf(app->status_msg, sizeof(app->status_msg), "Trust: %s", arg);
        }
        char dec[16] = "unset";
        if (app->rt->store && fly_store_trust_get(app->rt->store, tkey, dec) != FLY_OK) {
            snprintf(dec, sizeof(dec), "unset");
        }
        char msg[1200];
        snprintf(msg, sizeof(msg), "%s `%s`\n\nProject trust: **%s**\n\nSet with `/trust allow` or `/trust deny`.",
                 app->rt->workspace.id[0] ? "Workspace" : "Folder", tkey, dec);
        fly_blocks_push(&app->blocks, FLY_BLK_PROSE, "Trust", msg, false);
        app->auto_scroll = true;
        return;
    }
    if (strcmp(raw, "/workspaces") == 0 || strcmp(raw, "/workspace") == 0 || strncmp(raw, "/workspace ", 11) == 0) {
        const char *arg = strncmp(raw, "/workspace ", 11) == 0 ? raw + 11 : "";
        while (*arg == ' ') arg++;
        if (!app->rt->store) return;
        if (!arg[0] || strcmp(arg, "list") == 0) {
            refresh_workspaces(app);
            fly_buf_t wb;
            fly_buf_init(&wb);
            (void)fly_buf_append_cstr(&wb, "## Workspaces\n\n");
            if (app->workspace_count == 0) {
                (void)fly_buf_append_cstr(&wb, "No workspaces yet.\n\nUse `/workspace add [name] [path]` to create one for the current folder.");
            } else {
                for (size_t i = 0; i < app->workspace_count; i++) {
                    const fly_workspace_record_t *ws = &app->workspaces[i];
                    bool active = strcmp(ws->id, app->rt->workspace.id) == 0;
                    (void)fly_buf_append_fmt(&wb, "- **%s**%s — `%s`", ws->name, active ? " *(active)*" : "", ws->root_path);
                    if (ws->model_id[0]) (void)fly_buf_append_fmt(&wb, " · model `%s%s%s`", ws->model_provider, ws->model_provider[0] ? "/" : "", ws->model_id);
                    if (ws->thinking_level[0]) (void)fly_buf_append_fmt(&wb, " · thinking `%s`", ws->thinking_level);
                    if (ws->tool_mode[0]) (void)fly_buf_append_fmt(&wb, " · mode `%s`", ws->tool_mode);
                    if (ws->verify_cmd[0]) (void)fly_buf_append_fmt(&wb, " · verify `%s`", ws->verify_cmd);
                    (void)fly_buf_append_ch(&wb, '\n');
                    if (ws->notes[0]) (void)fly_buf_append_fmt(&wb, "  > %s\n", ws->notes);
                }
            }
            (void)fly_buf_append_cstr(&wb, "\nCommands: `/workspace add [name] [path]`, `open <name>`, `attach [name]`, `detach`, `edit <name|model|thinking|mode|verify|notes> <value>`, `delete <name>`");
            fly_blocks_append_markdown(&app->blocks, wb.data ? wb.data : "");
            fly_buf_free(&wb);
            app->auto_scroll = true;
            return;
        }
        if (strncmp(arg, "add", 3) == 0 && (arg[3] == '\0' || arg[3] == ' ')) {
            const char *rest = arg + 3;
            while (*rest == ' ') rest++;
            char name[128] = "", pbuf[1024] = "", rpath[1024] = "";
            if (rest[0]) {
                const char *sp = strchr(rest, ' ');
                if (sp) {
                    size_t nl = (size_t)(sp - rest);
                    if (nl >= sizeof(name)) nl = sizeof(name) - 1;
                    memcpy(name, rest, nl);
                    name[nl] = '\0';
                    while (*sp == ' ') sp++;
                    typed_path(app, sp, pbuf, sizeof(pbuf));
                } else {
                    snprintf(name, sizeof(name), "%s", rest);
                }
            }
            if (!pbuf[0]) snprintf(pbuf, sizeof(pbuf), "%s", app->rt->cwd);
            if (!realpath(pbuf, rpath)) snprintf(rpath, sizeof(rpath), "%s", pbuf);
            fly_workspace_record_t ws = {};
            fly_status_t st = fly_store_workspace_create(app->rt->store, name, rpath, &ws);
            if (st == FLY_ERR_ALREADY_EXISTS) {
                (void)fly_store_workspace_get_by_path(app->rt->store, rpath, &ws);
                snprintf(app->status_msg, sizeof(app->status_msg), "Workspace already exists: %s", ws.name);
            } else if (st != FLY_OK) {
                snprintf(app->status_msg, sizeof(app->status_msg), "Could not create workspace (%s)", fly_status_str(st));
                return;
            } else {
                snprintf(app->status_msg, sizeof(app->status_msg), "Created workspace %s", ws.name);
            }
            if (app->rt->session.id[0]) {
                (void)fly_store_session_set_workspace(app->rt->store, app->rt->session.id, ws.id);
                snprintf(app->rt->session.workspace_id, sizeof(app->rt->session.workspace_id), "%s", ws.id);
            }
            app->rt->workspace = ws;
            app->control_key_session[0] = '\0';
            fly_runtime_rebuild_system_prompt(app->rt);
            refresh_sessions(app);
            return;
        }
        if (strncmp(arg, "open ", 5) == 0) {
            if (app->is_streaming) {
                snprintf(app->status_msg, sizeof(app->status_msg), "Stop the agent before switching workspaces");
                return;
            }
            const char *who = arg + 5;
            while (*who == ' ') who++;
            fly_workspace_record_t ws = {};
            if (fly_store_workspace_find(app->rt->store, who, &ws) != FLY_OK) {
                snprintf(app->status_msg, sizeof(app->status_msg), "No workspace named \"%s\"", who);
                return;
            }
            (void)fly_store_workspace_touch(app->rt->store, ws.id);
            fly_session_record_t latest = {};
            if (fly_store_session_latest_for_workspace(app->rt->store, ws.id, &latest) == FLY_OK) {
                open_session_in_ui(app, latest.id);
            } else {
                app->rt->workspace = ws;
                (void)fly_runtime_set_cwd(app->rt, ws.root_path);
                if (fly_runtime_new_session(app->rt, nullptr, nullptr) == FLY_OK) {
                    clear_blocks_with_textures(app);
                    update_window_title(app);
                }
            }
            refresh_sessions(app);
            refresh_workspace_changes(app);
            app->stream_scroll_y = 0.0f;
            app->auto_scroll = true;
            snprintf(app->status_msg, sizeof(app->status_msg), "Workspace: %s", ws.name);
            return;
        }
        if (strcmp(arg, "attach") == 0 || strncmp(arg, "attach ", 7) == 0) {
            const char *who = arg[6] ? arg + 7 : "";
            while (*who == ' ') who++;
            fly_workspace_record_t ws = {};
            fly_status_t st = who[0] ? fly_store_workspace_find(app->rt->store, who, &ws)
                                     : fly_store_workspace_get_by_path(app->rt->store, app->rt->cwd, &ws);
            if (st != FLY_OK) {
                snprintf(app->status_msg, sizeof(app->status_msg), who[0] ? "No workspace named \"%s\"" : "No workspace for this folder — use /workspace add", who);
                return;
            }
            if (app->rt->session.id[0]) {
                (void)fly_store_session_set_workspace(app->rt->store, app->rt->session.id, ws.id);
                snprintf(app->rt->session.workspace_id, sizeof(app->rt->session.workspace_id), "%s", ws.id);
            }
            app->rt->workspace = ws;
            app->control_key_session[0] = '\0';
            fly_runtime_apply_workspace_defaults(app->rt, &ws);
            fly_runtime_rebuild_system_prompt(app->rt);
            refresh_sessions(app);
            snprintf(app->status_msg, sizeof(app->status_msg), "Attached session to workspace %s", ws.name);
            return;
        }
        if (strcmp(arg, "detach") == 0) {
            if (app->rt->session.id[0]) {
                (void)fly_store_session_set_workspace(app->rt->store, app->rt->session.id, nullptr);
                app->rt->session.workspace_id[0] = '\0';
            }
            memset(&app->rt->workspace, 0, sizeof(app->rt->workspace));
            app->control_key_session[0] = '\0';
            fly_runtime_rebuild_system_prompt(app->rt);
            refresh_sessions(app);
            snprintf(app->status_msg, sizeof(app->status_msg), "Session detached from workspace");
            return;
        }
        if (strncmp(arg, "edit ", 5) == 0) {
            if (!app->rt->workspace.id[0]) {
                snprintf(app->status_msg, sizeof(app->status_msg), "Not in a workspace — use /workspace add or open");
                return;
            }
            const char *rest = arg + 5;
            while (*rest == ' ') rest++;
            const char *sp = strchr(rest, ' ');
            char field[32] = "";
            const char *val = "";
            if (sp) {
                size_t fl = (size_t)(sp - rest);
                if (fl >= sizeof(field)) fl = sizeof(field) - 1;
                memcpy(field, rest, fl);
                field[fl] = '\0';
                val = sp + 1;
                while (*val == ' ') val++;
            } else {
                snprintf(field, sizeof(field), "%s", rest);
            }
            bool clear = !val[0] || strcmp(val, "none") == 0 || strcmp(val, "-") == 0;
            fly_workspace_record_t ws = app->rt->workspace;
            if (strcmp(field, "name") == 0 && val[0]) {
                snprintf(ws.name, sizeof(ws.name), "%s", val);
            } else if (strcmp(field, "model") == 0) {
                if (clear) { ws.model_provider[0] = '\0'; ws.model_id[0] = '\0'; }
                else {
                    const char *sl = strchr(val, '/');
                    if (sl && sl > val && sl[1]) {
                        snprintf(ws.model_provider, sizeof(ws.model_provider), "%.*s", (int)(sl - val), val);
                        snprintf(ws.model_id, sizeof(ws.model_id), "%s", sl + 1);
                    } else {
                        snprintf(ws.model_provider, sizeof(ws.model_provider), "%s", app->rt->provider_buf);
                        snprintf(ws.model_id, sizeof(ws.model_id), "%s", val);
                    }
                }
            } else if (strcmp(field, "thinking") == 0) {
                snprintf(ws.thinking_level, sizeof(ws.thinking_level), "%s", clear ? "" : val);
            } else if (strcmp(field, "mode") == 0) {
                if (!clear && strcmp(val, "auto") != 0 && strcmp(val, "ask") != 0 && strcmp(val, "readonly") != 0) {
                    snprintf(app->status_msg, sizeof(app->status_msg), "Mode must be auto, ask, or readonly");
                    return;
                }
                snprintf(ws.tool_mode, sizeof(ws.tool_mode), "%s", clear ? "" : val);
            } else if (strcmp(field, "verify") == 0) {
                snprintf(ws.verify_cmd, sizeof(ws.verify_cmd), "%s", clear ? "" : val);
            } else if (strcmp(field, "notes") == 0) {
                snprintf(ws.notes, sizeof(ws.notes), "%s", clear ? "" : val);
            } else {
                fly_blocks_push(&app->blocks, FLY_BLK_ERROR, "Workspace",
                                "Usage: /workspace edit <name|model|thinking|mode|verify|notes> <value>", false);
                app->auto_scroll = true;
                return;
            }
            if (fly_store_workspace_update(app->rt->store, &ws) == FLY_OK) {
                app->rt->workspace = ws;
                fly_runtime_apply_workspace_defaults(app->rt, &ws);
                refresh_workspaces(app);
                snprintf(app->status_msg, sizeof(app->status_msg), "Updated workspace %s (%s)", ws.name, field);
            }
            return;
        }
        if (strncmp(arg, "delete ", 7) == 0) {
            const char *who = arg + 7;
            while (*who == ' ') who++;
            fly_workspace_record_t ws = {};
            if (fly_store_workspace_find(app->rt->store, who, &ws) != FLY_OK) {
                snprintf(app->status_msg, sizeof(app->status_msg), "No workspace named \"%s\"", who);
                return;
            }
            if (fly_store_workspace_delete(app->rt->store, ws.id) == FLY_OK) {
                if (strcmp(app->rt->workspace.id, ws.id) == 0) {
                    memset(&app->rt->workspace, 0, sizeof(app->rt->workspace));
                    app->rt->session.workspace_id[0] = '\0';
                    fly_runtime_rebuild_system_prompt(app->rt);
                }
                refresh_sessions(app);
                snprintf(app->status_msg, sizeof(app->status_msg), "Deleted workspace %s (sessions kept)", ws.name);
            }
            return;
        }
        fly_blocks_push(&app->blocks, FLY_BLK_ERROR, "Workspace",
                        "Usage: /workspace [add [name] [path] | list | open <name> | attach [name] | detach | edit <field> <value> | delete <name>]", false);
        app->auto_scroll = true;
        return;
    }
    if (strcmp(raw, "/split") == 0 || strcmp(raw, "/2x2") == 0) {
        grid_toggle(app);
        return;
    }
    if (strcmp(raw, "/stop") == 0) {
        int n = stop_all(app);
        if (n == 0) snprintf(app->status_msg, sizeof(app->status_msg), "Nothing is running");
        else snprintf(app->status_msg, sizeof(app->status_msg), "Stopping %d agent%s...", n, n == 1 ? "" : "s");
        return;
    }
    if (strcmp(raw, "/delete-session") == 0) {
        delete_session_by_id(app, app->rt->session.id);
        return;
    }
    if (strcmp(raw, "/syntax") == 0 || strncmp(raw, "/syntax ", 8) == 0) {
        const char *arg = (raw[7] == ' ') ? raw + 8 : "";
        while (*arg == ' ') arg++;
        if (arg[0]) {
            app->syntax_theme = fly_syntax_theme_parse(arg);
            snprintf(g_syntax_save_str, sizeof(g_syntax_save_str), "%s", fly_syntax_theme_name(app->syntax_theme));
            snprintf(g_theme_save_str, sizeof(g_theme_save_str), "%s", theme_mode_name(app->theme_mode));
            snprintf(g_style_save_str, sizeof(g_style_save_str), "%s", style_vibe_name(app->style_vibe));
            (void)persist_config_toml(app->rt, app->rt->provider_buf, app->rt->model_buf, app->rt->base_url_buf);
            snprintf(app->status_msg, sizeof(app->status_msg), "Syntax: %s", fly_syntax_theme_name(app->syntax_theme));
        } else {
            fly_buf_t sb; fly_buf_init(&sb);
            (void)fly_buf_append_fmt(&sb, "Active syntax theme: **`%s`**\n\nAvailable:\n", fly_syntax_theme_name(app->syntax_theme));
            for (int i = 0; i < fly_syntax_theme_count(); i++) {
                (void)fly_buf_append_fmt(&sb, "- `/syntax %s`\n", fly_syntax_theme_name(i));
            }
            fly_blocks_push(&app->blocks, FLY_BLK_PROSE, "Syntax Themes", sb.data ? sb.data : "", false);
            fly_buf_free(&sb);
            app->auto_scroll = true;
        }
        return;
    }
    if (strcmp(raw, "/vibe") == 0 || strncmp(raw, "/vibe ", 6) == 0) {
        const char *arg = (raw[5] == ' ') ? raw + 6 : "";
        while (*arg == ' ') arg++;
        if (arg[0] == '\0') {
            app->style_vibe = (app->style_vibe == 0) ? 1 : 0;
        } else {
            app->style_vibe = parse_style_vibe(arg);
        }
        snprintf(g_theme_save_str, sizeof(g_theme_save_str), "%s", theme_mode_name(app->theme_mode));
        snprintf(g_style_save_str, sizeof(g_style_save_str), "%s", style_vibe_name(app->style_vibe));
        (void)persist_config_toml(app->rt, app->rt->provider_buf, app->rt->model_buf, app->rt->base_url_buf);
        snprintf(app->status_msg, sizeof(app->status_msg), "Style: %s", style_vibe_name(app->style_vibe));
        return;
    }
    if (strcmp(raw, "/cwd") == 0 || strncmp(raw, "/cwd ", 5) == 0) {
        const char *arg = (strcmp(raw, "/cwd") == 0) ? "" : (raw + 5);
        while (*arg == ' ') arg++;
        if (arg[0] == '\0') {
            SDL_ShowOpenFolderDialog(on_workspace_dir_picked, app, app->window,
                                     (app->rt->cwd[0] && strcmp(app->rt->cwd, "/") != 0) ? app->rt->cwd : nullptr,
                                     false);
            return;
        }
        char exp_path[2048];
        typed_path(app, arg, exp_path, sizeof(exp_path));
        arg = exp_path;
        if (fly_runtime_set_cwd(app->rt, arg) == FLY_OK) {
            snprintf(app->launch_cwd, sizeof(app->launch_cwd), "%s", app->rt->cwd);
            save_last_workspace_dir(app->rt->cwd);
            refresh_sessions(app);
            char msg[1280];
            snprintf(msg, sizeof(msg), "Workspace set to `%s` (%zu project doc%s loaded).",
                     app->rt->cwd, app->rt->project_doc_count, app->rt->project_doc_count == 1 ? "" : "s");
            fly_blocks_push(&app->blocks, FLY_BLK_PROSE, "Workspace", msg, false);
            snprintf(app->status_msg, sizeof(app->status_msg), "Workspace updated");
        } else {
            fly_blocks_push(&app->blocks, FLY_BLK_ERROR, "Workspace", "Directory not found.", false);
        }
        app->auto_scroll = true;
        return;
    }
    if (strcmp(raw, "/history") == 0) {
        palette_open(app, "history: ");
        return;
    }
    if (strcmp(raw, "/history test") == 0) {
        history_job_start(app, nullptr);
        return;
    }
    if (strcmp(raw, "/history import") == 0 || strncmp(raw, "/history import ", 16) == 0) {
        const char *arg = raw + 15;
        while (*arg == ' ') arg++;
        char path[1080];
        bool found = arg[0] != '\0' || shell_history_path(path, sizeof(path));
        if (arg[0]) typed_path(app, arg, path, sizeof(path));
        if (!fly_toml_get_bool(&app->rt->config, "history.save", true)) snprintf(app->status_msg, sizeof(app->status_msg), "Saving history is off (history.save in config.toml)");
        else if (!found) snprintf(app->status_msg, sizeof(app->status_msg), "No zsh or bash history found. Use /history import <file>");
        else history_job_start(app, path);
        return;
    }
    if (strcmp(raw, "/history clear") == 0) {
        bool cleared = app->rt->store && fly_store_history_clear(app->rt->store) == FLY_OK;
        if (cleared) history_free(&app->history);
        app->ghost_for[0] = '\0';
        snprintf(app->status_msg, sizeof(app->status_msg), "%s", cleared ? "Input history cleared, sessions kept" : "Couldn't clear the history");
        return;
    }
    if (strcmp(raw, "/find") == 0) {
        app->find.open = true;
        app->focus = FOCUS_FIND;
        gui_find_scan(&app->find, &app->blocks);
        caret_reset(app);
        return;
    }
    if (strcmp(raw, "/sessions") == 0 || strncmp(raw, "/sessions ", 10) == 0) {
        const char *arg = (raw[9] == ' ') ? raw + 10 : "";
        while (*arg == ' ') arg++;
        if (strcmp(arg, "bar") == 0 || strcmp(arg, "sidebar") == 0 || strcmp(arg, "outline") == 0) {
            app->show_sidebar = !app->show_sidebar;
            snprintf(app->status_msg, sizeof(app->status_msg), app->show_sidebar ? "Outline shown" : "Outline hidden");
        } else {
            palette_open(app, "session: ");
        }
        return;
    }
    if (strcmp(raw, "/hot") == 0 || strncmp(raw, "/hot ", 5) == 0) {
        const char *arg = (strlen(raw) > 5) ? raw + 5 : "";
        while (*arg == ' ') arg++;
        if (arg[0] != '\0') {
            char sym[64] = { 0 };
            char path[512] = { 0 };
            if (strchr(arg, '/') != nullptr || strstr(arg, ".c") != nullptr) {
                snprintf(path, sizeof(path), "%s", arg);
                derive_sym_from_path(arg, sym, sizeof(sym));
            } else {
                snprintf(sym, sizeof(sym), "%s", arg);
                snprintf(path, sizeof(path), "ext/%s.c", arg);
            }
            start_hot_mod_reload(app, sym, path);
        } else {
            fly_hot_mod_spec_t specs[8];
            size_t cnt = fly_hot_reload_poll_changes(nullptr, nullptr, specs, 8);
            if (cnt > 0) {
                start_hot_mod_reload(app, specs[0].sym, specs[0].rel_path);
            } else {
                snprintf(app->status_msg, sizeof(app->status_msg), "No modified ext/*.c modules (try /hot ext/<name>.c)");
            }
        }
        return;
    }
    if (strcmp(raw, "/reload") == 0) {
        start_hot_reload(app);
        return;
    }
    if (strcmp(raw, "/apps") == 0) {
        size_t wc = fly_host_ui_widget_count(app->rt->ext_state);
        fly_buf_t b;
        fly_buf_init(&b);
        if (wc == 0) {
            (void)fly_buf_append_cstr(&b, "No live `FLY_MOD_UI` mini-apps registered.");
        } else {
            (void)fly_buf_append_fmt(&b, "## Live Native Mini-Apps (%zu)\n\n", wc);
            for (size_t i = 0; i < wc; i++) {
                const fly_ui_widget_def_t *wd = fly_host_ui_widget_at(app->rt->ext_state, i);
                if (!wd || !wd->name) continue;
                (void)fly_buf_append_fmt(&b, "- **`%s`** — %s%s\n", wd->name,
                                         wd->description ? wd->description : (wd->title ? wd->title : "Live native widget"),
                                         wd->on_action ? " *(interactive C actions)*" : "");
            }
            (void)fly_buf_append_cstr(&b, "\nOpen in side drawer with `/app <name>`, or inline with `/app inline <name>`.\n"
                                          "Build your own in `ext/mini_<name>.c`, register in `fly.modules`, and hot-load with `/hot ext/mini_<name>.c`.");
        }
        fly_blocks_append_markdown(&app->blocks, b.data ? b.data : "");
        fly_buf_free(&b);
        app->auto_scroll = true;
        return;
    }
    if (strcmp(raw, "/app") == 0 || strncmp(raw, "/app ", 5) == 0) {
        const char *arg = (strcmp(raw, "/app") == 0) ? "" : (raw + 5);
        while (*arg == ' ') arg++;
        bool inline_mode = false;
        if (strncmp(arg, "inline ", 7) == 0) {
            inline_mode = true;
            arg += 7;
            while (*arg == ' ') arg++;
        }
        char aname[64] = "", aargs[256] = "";
        const char *sp = strchr(arg, ' ');
        if (sp) {
            size_t nl = (size_t)(sp - arg);
            if (nl >= sizeof(aname)) nl = sizeof(aname) - 1;
            memcpy(aname, arg, nl);
            aname[nl] = '\0';
            while (*sp == ' ') sp++;
            snprintf(aargs, sizeof(aargs), "%s", sp);
        } else {
            snprintf(aname, sizeof(aname), "%s", arg);
        }
        if (!open_mini_app(app, aname, aargs, inline_mode)) {
            fly_blocks_push(&app->blocks, FLY_BLK_ERROR, "Mini-App",
                            "No matching FLY_MOD_UI mini-app found. Run `/apps` to list installed mini-apps.", false);
            app->auto_scroll = true;
        }
        return;
    }
    if (strcmp(raw, "/ctx") == 0 || strcmp(raw, "/context") == 0) {
        if (app->show_drawer && app->drawer_mode == 5) {
            app->show_drawer = false;
        } else {
            app->show_drawer = true;
            app->drawer_mode = 5;
            if (app->drawer_w < 380.0f) app->drawer_w = 380.0f;
        }
        return;
    }
    if (strcmp(raw, "/map") == 0 || strncmp(raw, "/map ", 5) == 0) {
        const char *sub = (strcmp(raw, "/map") == 0) ? "" : (raw + 5);
        while (*sub == ' ') sub++;
        char target[1024];
        if (sub[0] == '/') snprintf(target, sizeof(target), "%s", sub);
        else if (sub[0]) snprintf(target, sizeof(target), "%s/%s", app->rt->cwd, sub);
        else snprintf(target, sizeof(target), "%s", app->rt->cwd);
        fly_buf_t mb;
        fly_buf_init(&mb);
        if (fly_repomap_build(target, 128, 24000, &mb) == FLY_OK && mb.len > 0) {
            char ttl[192];
            snprintf(ttl, sizeof(ttl), "Repo Map (%s)", sub[0] ? sub : ".");
            fly_blocks_push(&app->blocks, FLY_BLK_CODE, ttl, mb.data, false);
            snprintf(app->status_msg, sizeof(app->status_msg), "Repo map: %zu bytes", mb.len);
        } else {
            fly_blocks_push(&app->blocks, FLY_BLK_ERROR, "Repo Map", "No supported source files found or unreadable path.", false);
        }
        fly_buf_free(&mb);
        app->auto_scroll = true;
        return;
    }
    if (strcmp(raw, "/rewind") == 0 || strncmp(raw, "/rewind ", 8) == 0) {
        const char *arg = (strcmp(raw, "/rewind") == 0) ? "" : (raw + 8);
        while (*arg == ' ') arg++;
        bool do_apply = (strcmp(arg, "apply") == 0);
        char e_id[64] = "", ck_cwd[1024] = "", tree_sha[64] = "";
        if (!app->rt->store ||
            fly_store_checkpoint_latest(app->rt->store, app->rt->session.id, e_id, ck_cwd, sizeof(ck_cwd), tree_sha) != FLY_OK) {
            fly_blocks_push(&app->blocks, FLY_BLK_ERROR, "Rewind",
                            "No checkpoint recorded for this session yet. Send a turn in a git workspace first.", false);
            app->auto_scroll = true;
            return;
        }
        if (!do_apply) {
            fly_buf_t dstat;
            fly_buf_init(&dstat);
            (void)fly_checkpoint_diff_stat(ck_cwd, tree_sha, &dstat);
            fly_buf_t msg;
            fly_buf_init(&msg);
            (void)fly_buf_append_fmt(&msg,
                "Latest checkpoint: entry `%.12s` · tree `%.12s`\n"
                "Workspace: `%s`\n\n%s\n\n"
                "Run `/rewind apply` to restore workspace files (a safety snapshot is captured first).",
                e_id, tree_sha, ck_cwd,
                (dstat.len > 0 && dstat.data) ? dstat.data : "(workspace already matches checkpoint)");
            fly_blocks_append_markdown(&app->blocks, msg.data ? msg.data : "");
            fly_buf_free(&msg);
            fly_buf_free(&dstat);
        } else {
            char rerr[256] = "";
            if (rewind_files(app, ck_cwd, tree_sha, rerr, sizeof(rerr))) {
                char okm[1200];
                snprintf(okm, sizeof(okm), "Restored files in `%s` to checkpoint `%.12s`.", ck_cwd, tree_sha);
                fly_blocks_append_markdown(&app->blocks, okm);
                snprintf(app->status_msg, sizeof(app->status_msg), "Rewound to %.12s", tree_sha);
            } else {
                fly_blocks_push(&app->blocks, FLY_BLK_ERROR, "Rewind Failed", rerr[0] ? rerr : "git restore failed", false);
            }
        }
        app->auto_scroll = true;
        return;
    }
    if (strcmp(raw, "/worktree") == 0 || strncmp(raw, "/worktree ", 10) == 0) {
        const char *arg = (strcmp(raw, "/worktree") == 0) ? "status" : (raw + 10);
        while (*arg == ' ') arg++;
        if (strcmp(arg, "on") == 0) {
            /* Each pane gets its copy when it first runs, from that session's own folder. */
            app->grid_use_worktrees = true;
            snprintf(app->status_msg, sizeof(app->status_msg), "Isolation on: each pane works in its own copy");
        } else if (strcmp(arg, "off") == 0) {
            app->grid_use_worktrees = false;
            snprintf(app->status_msg, sizeof(app->status_msg), "Isolation off: panes share your folder");
        } else if (strcmp(arg, "clean") == 0) {
            bool any = false;
            for (int ws = 0; ws < 4; ws++) any = any || app->grid_wt_paths[ws][0];
            if (any) {
                char body[400];
                describe_worktree_loss(app, -1, body, sizeof(body));
                open_confirm(app, CONFIRM_CLEAN_WORKTREES, "Remove all isolated copies?", body, "Remove all");
            } else {
                app->grid_use_worktrees = false;
                snprintf(app->status_msg, sizeof(app->status_msg), "No isolated copies to remove");
            }
        } else if (strcmp(arg, "diff") == 0) {
            fly_buf_t out;
            fly_buf_init(&out);
            for (int ws = 0; ws < 4; ws++) {
                if (!app->grid_wt_paths[ws][0]) continue;
                fly_buf_t wd;
                fly_buf_init(&wd);
                (void)fly_worktree_diff(app->grid_wt_paths[ws], &wd);
                (void)fly_buf_append_fmt(&out, "### Pane %d (`%s`)\n```diff\n%s\n```\n",
                                         ws + 1, app->grid_wt_branches[ws],
                                         (wd.len > 0 && wd.data) ? wd.data : "(clean)");
                fly_buf_free(&wd);
            }
            fly_blocks_append_markdown(&app->blocks, out.len ? out.data : "No active worktrees.");
            fly_buf_free(&out);
        } else {
            fly_buf_t out;
            fly_buf_init(&out);
            (void)fly_buf_append_fmt(&out, "2x2 worktree isolation: **%s**\n\n", app->grid_use_worktrees ? "ON" : "OFF");
            bool any = false;
            for (int ws = 0; ws < 4; ws++) {
                if (app->grid_wt_paths[ws][0]) {
                    any = true;
                    (void)fly_buf_append_fmt(&out, "- Pane %d: `%s` → `%s`\n", ws + 1,
                                             app->grid_wt_branches[ws], app->grid_wt_paths[ws]);
                }
            }
            if (!any) (void)fly_buf_append_cstr(&out, "No active worktrees. Use `/worktree on`, `/worktree diff`, `/worktree off`, or `/worktree clean`.\n");
            fly_blocks_append_markdown(&app->blocks, out.data ? out.data : "");
            fly_buf_free(&out);
        }
        app->auto_scroll = true;
        return;
    }
    if (strcmp(raw, "/logs") == 0 || strcmp(raw, "/debug") == 0) {
        if (app->show_drawer && app->drawer_mode == 4) {
            app->show_drawer = false;
        } else {
            app->show_drawer = true;
            app->drawer_mode = 4;
            if (app->drawer_w < 480.0f) app->drawer_w = 480.0f;
            app->last_log_seq = fly_log_seq();
        }
        return;
    }
    if (strcmp(raw, "/xray") == 0 || strncmp(raw, "/xray ", 6) == 0) {
        const char *arg = raw[5] ? raw + 6 : "";
        while (*arg == ' ') arg++;
        if (strcmp(arg, "full") == 0) {
            fly_trace_set_capture_wire(true);
            snprintf(app->status_msg, sizeof(app->status_msg), "X-ray: capturing redacted wire payloads for new turns");
        } else if (strcmp(arg, "meta") == 0) {
            fly_trace_set_capture_wire(false);
            snprintf(app->status_msg, sizeof(app->status_msg), "X-ray: metadata only (wire bodies off)");
        } else if (strcmp(arg, "clear") == 0) {
            fly_trace_clear();
            app->xray_turn_idx = 0;
            app->xray_open_span = -1;
            snprintf(app->status_msg, sizeof(app->status_msg), "X-ray traces cleared");
            return;
        }
        if (!arg[0] && app->show_drawer && app->drawer_mode == 7) {
            app->show_drawer = false;
        } else {
            app->show_drawer = true;
            app->drawer_mode = 7;
            if (app->drawer_w < 480.0f) app->drawer_w = 480.0f;
            if (!app->xray_sections) app->xray_sections = 0x01u; /* Decisions & Safety open first */
            app->xray_turn_idx = 0;
            app->xray_open_span = -1;
            app->last_xray_seq = fly_trace_seq();
        }
        return;
    }
    if (strcmp(raw, "/tree") == 0) {
        char sum[256] = "";
        fly_viz_graph_t *g = fly_tree_build_session_dag(app->rt->store, app->rt->session.id, sum, sizeof(sum));
        if (g) {
            fly_blocks_push_viz(&app->blocks, FLY_BLK_GRAPH, g->title, g, fly_viz_graph_free);
            if (sum[0]) fly_blocks_append_markdown(&app->blocks, sum);
        } else {
            fly_blocks_push(&app->blocks, FLY_BLK_PROSE, "Session Tree", sum[0] ? sum : "No sessions.", false);
        }
        app->auto_scroll = true;
        return;
    }
    if (strcmp(raw, "/stats reset") == 0) {
        if (app->rt && app->rt->store && fly_store_output_savings_reset(app->rt->store) == FLY_OK) {
            fly_blocks_append_markdown(&app->blocks, "Cleared saved short-output statistics.");
            snprintf(app->status_msg, sizeof(app->status_msg), "Reset output savings");
        } else {
            snprintf(app->status_msg, sizeof(app->status_msg), "Could not reset output savings");
        }
        return;
    }
    if (strcmp(raw, "/stats") == 0) {
        uint64_t est = app->ctx_tokens;
        uint32_t win = app->rt->agent.config.model.context_window > 0 ? app->rt->agent.config.model.context_window : 200000u;
        double pct = ((double)est / (double)win) * 100.0;
        const fly_usage_t *u = &app->rt->session_usage;
        double cost = 0.0;
        char cost_lbl[32];
        if (fly_usage_cost(app->rt->model_buf, u, &cost)) snprintf(cost_lbl, sizeof(cost_lbl), "`$%.4f`", cost);
        else snprintf(cost_lbl, sizeof(cost_lbl), "no price known");
        char md[1152];
        snprintf(md, sizeof(md),
                 "## Session Stats\n\n"
                 "| Metric | Value |\n"
                 "| --- | --- |\n"
                 "| Provider / Model | `%s / %s` |\n"
                 "| Workspace | `%s` (%zu project doc%s) |\n"
                 "| Context (est.) | `%llu / %u` tokens (`%.1f%%`) |\n"
                 "| Compactions | `%u` |\n"
                 "| Input tokens | `%llu` |\n"
                 "| Output tokens | `%llu` |\n"
                 "| Cache read / write | `%llu / %llu` |\n"
                 "| Cost (%s) | %s |\n"
                 "| Messages in memory | `%zu` |\n",
                 app->rt->provider_buf, app->rt->model_buf,
                 app->rt->cwd[0] ? app->rt->cwd : "/",
                 app->rt->project_doc_count, app->rt->project_doc_count == 1 ? "" : "s",
                 (unsigned long long)est, win, pct,
                 app->rt->compact_count,
                 (unsigned long long)u->input,
                 (unsigned long long)u->output,
                 (unsigned long long)u->cache_read,
                 (unsigned long long)u->cache_write,
                 u->cost.total > 0.0 ? "reported" : "est.",
                 cost_lbl,
                 app->rt->agent.messages_len);
        fly_blocks_append_markdown(&app->blocks, md);
        char csum[256] = "";
        fly_viz_chart_t *ch = fly_usage_build_model_chart(app->rt->store, csum, sizeof(csum));
        if (ch) fly_blocks_push_viz(&app->blocks, FLY_BLK_CHART, ch->title, ch, fly_viz_chart_free);
        double today_cost = 0.0;
        fly_viz_chart_t *sp = fly_usage_build_daily_sparkline(app->rt->store, &today_cost);
        if (sp) fly_blocks_push_viz(&app->blocks, FLY_BLK_CHART, sp->title, sp, fly_viz_chart_free);
        if (csum[0]) fly_blocks_append_markdown(&app->blocks, csum);
        fly_output_saving_t sv[12];
        size_t svn = fly_store_output_savings(app->rt->store, sv, 12);
        if (svn > 0) {
            fly_buf_t sb;
            fly_buf_init(&sb);
            (void)fly_buf_append_cstr(&sb, "## Short Output\n\n| Command | Runs | Before | After | Saved |\n| --- | --- | --- | --- | --- |\n");
            for (size_t i = 0; i < svn; i++) {
                (void)fly_buf_append_fmt(&sb, "| `%s` | %llu | %.1f KB | %.1f KB | %.0f%% |\n", sv[i].filter, (unsigned long long)sv[i].runs, (double)sv[i].bytes_in / 1024.0,
                                         (double)sv[i].bytes_out / 1024.0, sv[i].bytes_in > 0 ? 100.0 * (1.0 - (double)sv[i].bytes_out / (double)sv[i].bytes_in) : 0.0);
            }
            if (sb.data) fly_blocks_append_markdown(&app->blocks, sb.data);
            fly_buf_free(&sb);
        }
        double budget = fly_toml_get_float(&app->rt->config, "daily_budget_usd", 0.0);
        if (budget > 0.0 && today_cost > budget) {
            char bw[192];
            snprintf(bw, sizeof(bw), "**Budget warning:** Today's estimated spend (`$%.3f`) exceeds `daily_budget_usd = %.2f`.", today_cost, budget);
            fly_blocks_push(&app->blocks, FLY_BLK_ERROR, "Budget Alert", bw, false);
        }
        app->auto_scroll = true;
        return;
    }
    if (strcmp(raw, "/compact") == 0 || strncmp(raw, "/compact ", 9) == 0) {
        if (app->is_streaming) {
            snprintf(app->status_msg, sizeof(app->status_msg), "Wait for response before compacting");
            return;
        }
        const char *focus = (strcmp(raw, "/compact") == 0) ? "" : (raw + 9);
        while (*focus == ' ') focus++;
        free(app->compact_focus);
        app->compact_focus = focus[0] ? strdup(focus) : nullptr;
        fly_cancel_reset(&app->rt->agent.cancel);
        app->main_stopped = false;
        app->stream_start_ms = fly_now_ms();
        app->stream_chars = 0;
        app->is_streaming = true;
        app->compacting = true;
        if (pthread_create(&app->worker, nullptr, compact_worker_main, app) == 0) {
            app->worker_active = true;
        } else {
            app->is_streaming = false;
            app->compacting = false;
            fly_blocks_push(&app->blocks, FLY_BLK_ERROR, "Compact", "Couldn't start the compaction thread.", false);
        }
        return;
    }
    if (strcmp(raw, "/mode") == 0 || strncmp(raw, "/mode ", 6) == 0) {
        const char *arg = (strcmp(raw, "/mode") == 0) ? "" : (raw + 6);
        while (*arg == ' ') arg++;
        const char *next = arg;
        if (next[0] == '\0') {
            next = (app->rt->tool_mode == 0) ? "ask" : (app->rt->tool_mode == 1 ? "readonly" : "auto");
        }
        if (!set_tool_mode(app, next)) {
            fly_blocks_push(&app->blocks, FLY_BLK_ERROR, "Mode", "Usage: /mode [auto|ask|readonly]", false);
            app->auto_scroll = true;
        }
        return;
    }
    if (strcmp(raw, "/short-output") == 0 || strncmp(raw, "/short-output ", 14) == 0) {
        const char *arg = raw + 13;
        while (*arg == ' ') arg++;
        if (!arg[0] || strcmp(arg, "on") == 0 || strcmp(arg, "off") == 0) {
            set_short_output(app, arg[0] ? strcmp(arg, "on") == 0 : app->rt->tool_env.full_output);
        } else {
            fly_blocks_push(&app->blocks, FLY_BLK_ERROR, "Short output", "Usage: /short-output [on|off]", false);
            app->auto_scroll = true;
        }
        return;
    }
    if (strcmp(raw, "/fork") == 0) {
        if (!app->is_streaming && fly_runtime_fork_session(app->rt, nullptr, 0) == FLY_OK) {
            load_session_blocks(app, app->rt->session.id);
            refresh_sessions(app);
            snprintf(app->status_msg, sizeof(app->status_msg), "Forked: %.48s", app->rt->session.name);
        }
        return;
    }

    /* In 2x2 mode, run true parallel independent agent workers per quadrant! */
    if ((app->grid_2x2 && app->pending_img_count == 0) || active_live_pane(app) >= 0) {
        int s = app->grid_active;
        if (s >= 0 && s < 4) {
            if (app->qworkers[s].running) {
                if (app->q_queue_len[s] < 8) {
                    app->q_prompt_queue[s][app->q_queue_len[s]++] = strdup(raw);
                    snprintf(app->status_msg, sizeof(app->status_msg), "Pane %d queued (%zu)", s + 1, app->q_queue_len[s]);
                } else {
                    snprintf(app->status_msg, sizeof(app->status_msg), "Pane %d queue is full", s + 1);
                    app->submit_rejected = true;
                }
                return;
            }
            if (!launch_quad_worker(app, s, raw)) app->submit_rejected = true;
            return;
        }
    }

    if (app->compacting || app->shell_running) {
        if (prompt_queue_push(app, raw)) {
            snprintf(app->status_msg, sizeof(app->status_msg), "Queued (%zu)", app->prompt_queue_len);
        } else {
            snprintf(app->status_msg, sizeof(app->status_msg), "The queue is full");
            app->submit_rejected = true;
        }
        return;
    }

    /* Mid-stream steering: pressing Enter while streaming steers the running agent! */
    if (app->is_streaming) {
        fly_message_t smsg = {};
        if (fly_message_init_user_text(&smsg, raw, fly_now_ms()) == FLY_OK) {
            (void)fly_agent_steer(&app->rt->agent, &smsg);
            fly_message_free(&smsg);
            fly_ui_block_t *ub = fly_blocks_push(&app->blocks, FLY_BLK_USER, "You", raw, false);
            if (ub) snprintf(ub->meta, sizeof(ub->meta), "steered");
            app->auto_scroll = true;
            snprintf(app->status_msg, sizeof(app->status_msg), "Steered mid-run");
        }
        return;
    }
    if (!app->is_streaming && app->edit_fork_text[0] != '\0') {
        fly_status_t fst = fly_runtime_fork_before_text(app->rt, app->edit_fork_text);
        app->edit_fork_text[0] = '\0';
        if (fst == FLY_OK) {
            load_session_blocks(app, app->rt->session.id);
            refresh_sessions(app);
            snprintf(app->status_msg, sizeof(app->status_msg), "Branched turn on %.12s", app->rt->session.id);
        }
    }
    launch_single_prompt(app, raw);
}

/* Put text in the composer; an unsent draft goes to history so Up brings it back. */
static void composer_replace(gui_app_t *app, const char *text) {
    if (app->input_len > 0 && strcmp(app->input_buf, text) != 0) history_push(&app->history, app->input_buf, app->rt->cwd, 1);
    size_t n = fly_utf8_clip(text, strlen(text), sizeof(app->input_buf) - 1);
    memmove(app->input_buf, text, n);
    app->input_buf[n] = '\0';
    app->input_len = n;
    app->input_caret = n;
    app->focus = FOCUS_COMPOSER;
    input_sel_clear(app);
    caret_reset(app);
}

/* Up/Down through sent prompts; the draft being written is kept at the end. */
static void history_step(gui_app_t *app, int dir) {
    history_vec_t *h = &app->history;
    int next = h->cursor + dir;
    if (next < 0 || next > (int)h->count) return;
    if (h->cursor == (int)h->count) {
        free(app->draft_stash);
        app->draft_stash = strdup(app->input_buf);
    }
    h->cursor = next;
    const char *t = next < (int)h->count ? h->items[next].text : (app->draft_stash ? app->draft_stash : "");
    snprintf(app->input_buf, sizeof(app->input_buf), "%s", t);
    app->input_len = strlen(app->input_buf);
    app->input_caret = app->input_len;
}

/* If the text seems to hold a secret, ask first and return true. `!` commands never reach the model. */
static bool ask_before_secret(gui_app_t *app, const char *text, bool queue) {
    while (*text == ' ' || *text == '\n' || *text == '\r') text++;
    if (*text == '!' || !app->rt->store || !fly_toml_get_bool(&app->rt->config, "guardrails.redact_secrets", true)) return false;
    char *clean = fly_store_redact(app->rt->store, text);
    if (clean && strcmp(clean, text) == 0) {
        free(clean);
        return false;
    }
    char part[128] = "";
    if (clean) { /* what was found, shown with the secret already hidden */
        size_t at = 0, len = strlen(clean);
        while (clean[at] && clean[at] == text[at]) at++;
        size_t from = at > 40 ? at - 40 : 0;
        while (from < at && ((unsigned char)clean[from] & 0xC0) == 0x80) from++;
        int n = (int)fly_utf8_clip(clean + from, len - from, 90);
        snprintf(part, sizeof(part), "%s%.*s%s", from > 0 ? "..." : "", n, clean + from, from + (size_t)n < len ? "..." : "");
        for (char *p = part; *p; p++) if (*p == '\n') *p = ' ';
    }
    free(clean);
    char body[400];
    snprintf(body, sizeof(body), "%s\n\nThe model provider would get the full text. Only the copy saved on this computer hides it.",
             part[0] ? part : "Couldn't check this text for secrets.");
    app->confirm_queue = queue;
    open_confirm(app, CONFIRM_SEND_SECRET, "This looks like a password or key", body, "Send anyway (" FLY_MOD_LABEL "+Enter)");
    return true;
}

/* Send or queue the composer text; it is cleared only if something accepted it. */
static void composer_send(gui_app_t *app, bool queue, bool checked) {
    char *text = strdup(app->input_buf);
    if (!text) return;
    if (!checked && ask_before_secret(app, text, queue)) {
        free(text);
        return;
    }
    app->submit_rejected = false;
    if (queue && app->is_streaming) {
        app->submit_rejected = !prompt_queue_push(app, text);
        if (app->submit_rejected) snprintf(app->status_msg, sizeof(app->status_msg), "The queue is full");
        else snprintf(app->status_msg, sizeof(app->status_msg), "Queued (%zu)", app->prompt_queue_len);
    } else {
        submit_prompt(app, text);
    }
    free(text);
    if (app->submit_rejected) return;
    input_sel_clear(app);
    app->input_buf[0] = '\0';
    app->input_len = 0;
    app->input_caret = 0;
    app->edit_fork_text[0] = '\0';
}

static void composer_submit(gui_app_t *app) {
    composer_send(app, false, false);
}

/* ------------------------------------------------------------------------- */
/* Clay UI builder.                                                          */
/* ------------------------------------------------------------------------- */

static uint32_t sel_record_line(gui_app_t *app, uint32_t block_id, size_t start, size_t end,
                                uint16_t font_id, uint16_t font_size) {
    if (block_id == 0 || app->sel_line_count >= 4096) return UINT32_MAX;
    if (app->sel_line_count == app->sel_line_cap) {
        size_t ncap = (app->sel_line_cap == 0) ? 256 : app->sel_line_cap * 2;
        if (ncap > 4096) ncap = 4096;
        sel_line_rec_t *nr = (sel_line_rec_t *)realloc(app->sel_lines, ncap * sizeof(sel_line_rec_t));
        if (!nr) return UINT32_MAX;
        app->sel_lines = nr;
        app->sel_line_cap = ncap;
    }
    uint32_t idx = (uint32_t)app->sel_line_count++;
    app->sel_lines[idx] = (sel_line_rec_t){
        .block_id = block_id, .line_start = start, .line_end = end,
        .font_id = font_id, .font_size = font_size,
    };
    return idx;
}

static void emit_wrapped_text_sel(gui_app_t *app, uint32_t sel_block_id, size_t base_off,
                                  const char *text, size_t len,
                                  uint16_t font_id, uint16_t font_size, float max_w, Clay_Color color) {
    fly_wrapped_line_t *lines = nullptr;
    size_t count = 0;
    fly_text_wrap(&app->te, text, len, font_id, font_size, max_w, &lines, &count);
    for (size_t i = 0; i < count; i++) {
        Clay_String s = str_arena_put(&app->sarena, text + lines[i].start, lines[i].end - lines[i].start);
        uint32_t sid = sel_record_line(app, sel_block_id, base_off + lines[i].start, base_off + lines[i].end, font_id, font_size);
        if (sid != UINT32_MAX) {
            CLAY({ .id = CLAY_IDI("SelLn", sid), .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) } } }) {
                if (s.length == 0) {
                    CLAY({ .layout = { .sizing = { CLAY_SIZING_FIXED(1), CLAY_SIZING_FIXED((float)font_size * 0.6f) } } }) {}
                } else {
                    CLAY_TEXT(s, CLAY_TEXT_CONFIG({ .fontId = font_id, .fontSize = font_size, .textColor = color }));
                }
            }
        } else if (s.length == 0) {
            CLAY({ .layout = { .sizing = { CLAY_SIZING_FIXED(1), CLAY_SIZING_FIXED((float)font_size * 0.6f) } } }) {}
        } else {
            CLAY_TEXT(s, CLAY_TEXT_CONFIG({ .fontId = font_id, .fontSize = font_size, .textColor = color }));
        }
    }
    free(lines);
}

void emit_wrapped_text(gui_app_t *app, const char *text, size_t len,
                              uint16_t font_id, uint16_t font_size, float max_w, Clay_Color color) {
    emit_wrapped_text_sel(app, 0, 0, text, len, font_id, font_size, max_w, color);
}

static void open_config_modal(gui_app_t *app) {
    static const char *const k_provs[3] = { "anthropic", "openai-completions", "openai-responses" };
    app->cfg_provider_idx = 0;
    for (int i = 0; i < 3; i++) {
        if (strcmp(app->rt->provider_buf, k_provs[i]) == 0) { app->cfg_provider_idx = i; break; }
    }
    snprintf(app->cfg_name, sizeof(app->cfg_name), "%s",
             app->rt->active_profile[0] ? app->rt->active_profile : app->rt->provider_buf);
    app->cfg_name_len = strlen(app->cfg_name);
    app->cfg_name_caret = app->cfg_name_len;
    snprintf(app->cfg_model, sizeof(app->cfg_model), "%s", app->rt->model_buf);
    app->cfg_model_len = strlen(app->cfg_model);
    app->cfg_model_caret = app->cfg_model_len;
    app->cfg_aux[0] = '\0';
    if (app->rt->active_profile[0]) {
        for (size_t pi = 0; pi < app->rt->profile_count; pi++) {
            if (strcmp(app->rt->profiles[pi].name, app->rt->active_profile) == 0) {
                snprintf(app->cfg_aux, sizeof(app->cfg_aux), "%s", app->rt->profiles[pi].aux_model);
                break;
            }
        }
    }
    app->cfg_aux_len = strlen(app->cfg_aux);
    app->cfg_aux_caret = app->cfg_aux_len;
    app->cfg_mcp_cmd[0] = '\0';
    app->cfg_mcp_cmd_len = 0;
    app->cfg_mcp_cmd_caret = 0;
    snprintf(app->cfg_url, sizeof(app->cfg_url), "%s", app->rt->base_url_buf);
    app->cfg_url_len = strlen(app->cfg_url);
    app->cfg_url_caret = app->cfg_url_len;
    app->cfg_key[0] = '\0';
    app->cfg_key_len = 0;
    app->cfg_key_caret = 0;
    app->cfg_theme_mode = app->theme_mode;
    app->cfg_style_vibe = app->style_vibe;
    app->cfg_syntax_theme = app->syntax_theme;
    app->cfg_pick_target = 0;
    app->show_drawer = true;
    app->drawer_mode = 3;
    if (app->drawer_w < 520.0f) app->drawer_w = 520.0f;
    app->show_models = false;
    app->show_palette = false;
    app->focus = (app->cfg_tab == 0) ? FOCUS_CFG_MODEL : ((app->cfg_tab == 3) ? FOCUS_CFG_MCP : FOCUS_COMPOSER);
    caret_reset(app);
    if (app->models_count == 0) start_cfg_models_fetch(app);
}

static void write_toml_escaped(FILE *fp, const char *key, const char *val) {
    fprintf(fp, "%s = \"", key);
    for (const char *p = val ? val : ""; *p; p++) {
        if (*p == '\\' || *p == '"') fputc('\\', fp);
        else if (*p == '\n' || *p == '\r') continue;
        fputc(*p, fp);
    }
    fputs("\"\n", fp);
}

static bool persist_skip_managed_key(const char *k) {
    if (!k) return true;
    static const char *const k_exact[] = {
        "default_provider", "default_model", "base_url", "thinking_level",
        "theme", "style", "syntax_theme", "active_profile", "mcp.commands", "tool_mode", "zoom", "short_output",
    };
    for (size_t i = 0; i < sizeof(k_exact) / sizeof(k_exact[0]); i++) {
        if (strcmp(k, k_exact[i]) == 0) return true;
    }
    if (strncmp(k, "providers.", 10) == 0 || strncmp(k, "remotes.", 8) == 0) return true;
    return false;
}

static bool persist_skip_managed_or_toplevel(const char *k) {
    return persist_skip_managed_key(k) || strchr(k, '.') == nullptr;
}

static const char *tool_mode_name(uint8_t mode) {
    return mode == 1 ? "ask" : (mode == 2 ? "readonly" : "auto");
}

static float g_zoom_save = 1.0f;

static float zoom_clamp(float z) {
    return z >= 0.7f && z <= 2.5f ? z : (z > 2.5f ? 2.5f : (z > 0.0f ? 0.7f : 1.0f));
}

static bool persist_config_toml(const fly_runtime_t *rt, const char *prov, const char *model, const char *base_url) {
    const char *home = getenv("HOME");
    if (!home || !home[0]) return false;
    char dir[1024], tmp_path[1100], final_path[1080];
    snprintf(dir, sizeof(dir), "%s/.fly", home);
    (void)mkdir(dir, 0700);
    snprintf(tmp_path, sizeof(tmp_path), "%s/config.toml.new", dir);
    snprintf(final_path, sizeof(final_path), "%s/config.toml", dir);

    FILE *fp = fopen(tmp_path, "wb");
    if (!fp) return false;
    write_toml_escaped(fp, "default_provider", prov);
    write_toml_escaped(fp, "default_model", model);
    write_toml_escaped(fp, "base_url", base_url);
    write_toml_escaped(fp, "thinking_level", thinking_name(rt->agent.config.thinking_level));
    write_toml_escaped(fp, "tool_mode", tool_mode_name(rt->tool_mode));
    fprintf(fp, "short_output = %s\n", rt->tool_env.full_output ? "false" : "true");
    if (g_zoom_save != 1.0f) fprintf(fp, "zoom = %.2f\n", (double)g_zoom_save);
    /* Theme & visual vibe preferences persisted alongside core config. */
    if (g_theme_save_str[0]) write_toml_escaped(fp, "theme", g_theme_save_str);
    if (g_style_save_str[0]) write_toml_escaped(fp, "style", g_style_save_str);
    if (g_syntax_save_str[0]) write_toml_escaped(fp, "syntax_theme", g_syntax_save_str);
    /* Preserve unmanaged top-level keys first, then emit profiles/MCP/other sections cleanly. */
    for (size_t i = 0; i < rt->config.len; i++) {
        const char *k = rt->config.entries[i].key;
        if (!k || strchr(k, '.') != nullptr || persist_skip_managed_key(k)) continue;
        fly_toml_doc_t single = { .entries = &rt->config.entries[i], .len = 1, .cap = 1 };
        fly_toml_write_filtered(&single, fp, nullptr);
    }
    fly_runtime_profiles_write_toml(rt, fp);
    fly_runtime_mcp_write_toml(rt, fp);
    fly_runtime_remotes_write_toml(rt, fp);
    /* Preserve all other sections ([lsp], [guardrails], [web.search], [web.fetch], [stdio_tools], etc.). */
    fly_toml_write_filtered(&rt->config, fp, persist_skip_managed_or_toplevel);
    if (fclose(fp) != 0) {
        remove(tmp_path);
        return false;
    }
    (void)chmod(tmp_path, 0600);
    if (rename(tmp_path, final_path) != 0) {
        remove(tmp_path);
        return false;
    }
    return true;
}

/* Applies to the main agent, every running pane, and future launches. */
static bool apply_visuals(gui_app_t *app) {
    app->theme_mode = app->cfg_theme_mode;
    app->style_vibe = app->cfg_style_vibe;
    app->syntax_theme = app->cfg_syntax_theme;
    resolve_theme(app);
    snprintf(g_theme_save_str, sizeof(g_theme_save_str), "%s", theme_mode_name(app->theme_mode));
    snprintf(g_style_save_str, sizeof(g_style_save_str), "%s", style_vibe_name(app->style_vibe));
    snprintf(g_syntax_save_str, sizeof(g_syntax_save_str), "%s", fly_syntax_theme_name(app->syntax_theme));
    bool ok = persist_config_toml(app->rt, app->rt->provider_buf, app->rt->model_buf, app->rt->base_url_buf);
    snprintf(app->status_msg, sizeof(app->status_msg), ok ? "Appearance saved" : "Appearance changed, but not saved");
    return ok;
}

static bool set_tool_mode(gui_app_t *app, const char *mode) {
    if (fly_runtime_set_tool_mode(app->rt, mode) != FLY_OK) return false;
    app->mode_chosen = true;
    for (int s = 0; s < 4; s++) {
        if (!app->qworkers[s].mu_init) continue;
        pthread_mutex_lock(&app->qworkers[s].mu);
        if (app->qworkers[s].live_rt) app->qworkers[s].live_rt->tool_mode = app->rt->tool_mode;
        pthread_mutex_unlock(&app->qworkers[s].mu);
    }
    bool ok = persist_config_toml(app->rt, app->rt->provider_buf, app->rt->model_buf, app->rt->base_url_buf);
    snprintf(app->status_msg, sizeof(app->status_msg), ok ? "Tool mode: %s" : "Tool mode: %s (not saved)", mode);
    return true;
}

static void set_short_output(gui_app_t *app, bool on) {
    app->rt->tool_env.full_output = !on;
    for (int s = 0; s < 4; s++) {
        if (!app->qworkers[s].mu_init) continue;
        pthread_mutex_lock(&app->qworkers[s].mu);
        if (app->qworkers[s].live_rt) app->qworkers[s].live_rt->tool_env.full_output = !on;
        pthread_mutex_unlock(&app->qworkers[s].mu);
    }
    bool ok = persist_config_toml(app->rt, app->rt->provider_buf, app->rt->model_buf, app->rt->base_url_buf);
    snprintf(app->status_msg, sizeof(app->status_msg), "Short output: %s%s", on ? "on" : "off, the model reads full output", ok ? "" : " (not saved)");
}

static void add_mcp_server(gui_app_t *app) {
    if (app->cfg_mcp_cmd_len == 0) return;
    (void)fly_runtime_mcp_command_add(app->rt, app->cfg_mcp_cmd);
    (void)persist_config_toml(app->rt, app->rt->provider_buf, app->rt->model_buf, app->rt->base_url_buf);
    app->cfg_mcp_cmd[0] = '\0';
    app->cfg_mcp_cmd_len = 0;
    app->cfg_mcp_cmd_caret = 0;
    snprintf(app->status_msg, sizeof(app->status_msg), "Added MCP server (click Reload)");
}

typedef struct rem_res_hdr_t {
    int                     op; /* 0=test, 1=connect, 2=ws_open, 3=set_cwd, 4=list_dirs, 5=new_sess, 6=switch_sess, 7=list_sess */
    char                    name[64];
    fly_remote_conn_t      *conn;
    fly_remote_state_t      state;
    fly_workspace_record_t *ws_list;
    size_t                  ws_count;
    fly_session_record_t   *sess_list;
    size_t                  sess_count;
    fly_remote_msg_t       *msgs;
    size_t                  msg_count;
    fly_remote_dir_list_t   dirs;
} rem_res_hdr_t;

typedef struct rem_job_t {
    gui_app_t          *app;
    int                 op;
    fly_remote_server_t srv;
    fly_remote_conn_t  *conn;
    char                arg[1024];
    bool                show_hidden;
} rem_job_t;

static void remote_stream_event_cb(
    fly_remote_ev_kind_t kind,
    const char          *tool_name,
    const char          *tool_call_id,
    const char          *text,
    bool                 is_error,
    void                *ctx
) {
    gui_app_t *app = (gui_app_t *)ctx;
    if (!app) return;
    switch (kind) {
        case FLY_REM_EV_TEXT_DELTA:
            if (text && text[0]) ui_ev_push_id_sid(&app->evq, UI_EV_TEXT_DELTA, nullptr, nullptr, nullptr, text, false);
            break;
        case FLY_REM_EV_THINKING_DELTA:
            if (text && text[0]) ui_ev_push_id_sid(&app->evq, UI_EV_THINKING_DELTA, nullptr, nullptr, nullptr, text, false);
            break;
        case FLY_REM_EV_TOOL_START:
            ui_ev_push_id_sid(&app->evq, UI_EV_TOOL_START, tool_name, tool_call_id, nullptr, nullptr, false);
            break;
        case FLY_REM_EV_TOOL_UPDATE:
            ui_ev_push_id_sid(&app->evq, UI_EV_TOOL_UPDATE, tool_name, tool_call_id, nullptr, text, false);
            break;
        case FLY_REM_EV_TOOL_END:
            ui_ev_push_id_sid(&app->evq, UI_EV_TOOL_END, tool_name, tool_call_id, nullptr, text, is_error);
            break;
        case FLY_REM_EV_ERROR:
            ui_ev_push_id_sid(&app->evq, UI_EV_ERROR, tool_name, nullptr, nullptr, text, true);
            break;
        case FLY_REM_EV_APPROVAL: {
            if (!text || !text[0]) break;
            fly_arena_t aa;
            fly_arena_init(&aa, 4096u);
            fly_json_t *aj = nullptr;
            char perr[64] = "";
            if (fly_json_parse(&aa, text, strlen(text), &aj, perr, sizeof(perr)) == FLY_OK && aj && aj->kind == FLY_JSON_OBJECT) {
                const fly_json_t *v;
                const char *args_s = (v = fly_json_obj_get(aj, "argsJson")) && v->kind == FLY_JSON_STRING ? v->as.string.ptr : "";
                const char *cwd_s  = (v = fly_json_obj_get(aj, "cwd")) && v->kind == FLY_JSON_STRING ? v->as.string.ptr : "";
                const char *pre_s  = (v = fly_json_obj_get(aj, "prefix")) && v->kind == FLY_JSON_STRING ? v->as.string.ptr : "";
                bool can_exact = (v = fly_json_obj_get(aj, "canExact")) && v->kind == FLY_JSON_BOOL && v->as.boolean;
                bool can_tool  = (v = fly_json_obj_get(aj, "canTool")) && v->kind == FLY_JSON_BOOL && v->as.boolean;
                bool unconf    = (v = fly_json_obj_get(aj, "unconfined")) && v->kind == FLY_JSON_BOOL && v->as.boolean;
                pthread_mutex_lock(&app->approval_mu);
                app->approval_busy = true;
                app->approval_decided = false;
                app->approval_answer = FLY_APPROVE_NO;
                app->approval_slot = -1;
                free(app->approval_text);
                app->approval_text = strdup(args_s[0] ? args_s : (tool_name ? tool_name : "tool"));
                snprintf(app->approval_tool, sizeof(app->approval_tool), "%s", tool_name ? tool_name : "tool");
                snprintf(app->approval_cwd, sizeof(app->approval_cwd), "%s", cwd_s);
                snprintf(app->approval_prefix, sizeof(app->approval_prefix), "%s", pre_s);
                app->approval_can_exact = can_exact;
                app->approval_can_tool = can_tool;
                app->approval_unconfined = unconf;
                snprintf(app->remote_approval_id, sizeof(app->remote_approval_id), "%s", tool_call_id ? tool_call_id : "");
                pthread_mutex_unlock(&app->approval_mu);
                ui_ev_push(&app->evq, UI_EV_APPROVAL_REQ, nullptr, nullptr, false);
            }
            fly_arena_destroy(&aa);
            break;
        }
        case FLY_REM_EV_SETTLED:
            ui_ev_push_id_sid(&app->evq, UI_EV_RUN_DONE, nullptr, nullptr, nullptr, text, is_error);
            break;
    }
}

static void *remote_worker_main(void *arg) {
    rem_job_t *j = (rem_job_t *)arg;
    gui_app_t *app = j->app;
    char err[256] = "";
    char msg[256] = "";
    bool ok = false;

    rem_res_hdr_t *res = calloc(1, sizeof(*res));
    if (res) {
        res->op = j->op;
        snprintf(res->name, sizeof(res->name), "%s", j->srv.name);
        if (j->op == 0) {
            ok = fly_remote_ping(&j->srv, msg, sizeof(msg), err, sizeof(err));
        } else if (j->op == 1) {
            res->conn = fly_remote_connect(&j->srv, &res->state, remote_stream_event_cb, app, err, sizeof(err));
            if (res->conn) {
                ok = true;
                (void)fly_remote_set_approval_mode(res->conn, true);
                (void)fly_remote_workspace_list(res->conn, &res->ws_list, &res->ws_count, nullptr, 0);
                (void)fly_remote_list_sessions(res->conn, 100u, &res->sess_list, &res->sess_count, nullptr, 0);
                (void)fly_remote_get_messages(res->conn, &res->msgs, &res->msg_count, nullptr, 0);
                snprintf(msg, sizeof(msg), "Connected to %s (%s)", j->srv.name, res->state.cwd[0] ? res->state.cwd : "~");
            }
        } else if (j->op == 2) {
            ok = fly_remote_workspace_open(j->conn, j->arg, &res->state, err, sizeof(err));
            if (ok) {
                (void)fly_remote_list_sessions(j->conn, 100u, &res->sess_list, &res->sess_count, nullptr, 0);
                (void)fly_remote_get_messages(j->conn, &res->msgs, &res->msg_count, nullptr, 0);
                snprintf(msg, sizeof(msg), "Switched remote workspace to %s", res->state.workspace_name[0] ? res->state.workspace_name : res->state.cwd);
            }
        } else if (j->op == 3) {
            ok = fly_remote_set_cwd(j->conn, j->arg, &res->state, err, sizeof(err));
            if (ok) {
                (void)fly_remote_list_sessions(j->conn, 100u, &res->sess_list, &res->sess_count, nullptr, 0);
                (void)fly_remote_get_messages(j->conn, &res->msgs, &res->msg_count, nullptr, 0);
                snprintf(msg, sizeof(msg), "Remote folder: %s", res->state.cwd);
            }
        } else if (j->op == 4) {
            ok = fly_remote_list_dirs(j->conn, j->arg, j->show_hidden, &res->dirs, err, sizeof(err));
            if (ok) snprintf(msg, sizeof(msg), "%s", res->dirs.path);
        } else if (j->op == 5) {
            ok = fly_remote_new_session(j->conn, &res->state, err, sizeof(err));
            if (ok) {
                (void)fly_remote_list_sessions(j->conn, 100u, &res->sess_list, &res->sess_count, nullptr, 0);
                snprintf(msg, sizeof(msg), "New remote session");
            }
        } else if (j->op == 6) {
            ok = fly_remote_switch_session(j->conn, j->arg, &res->state, err, sizeof(err));
            if (ok) {
                (void)fly_remote_get_messages(j->conn, &res->msgs, &res->msg_count, nullptr, 0);
                snprintf(msg, sizeof(msg), "Switched remote session");
            }
        } else if (j->op == 7) {
            ok = fly_remote_list_sessions(j->conn, 100u, &res->sess_list, &res->sess_count, err, sizeof(err));
            if (ok) snprintf(msg, sizeof(msg), "Remote sessions refreshed");
        }
    } else {
        snprintf(err, sizeof(err), "Out of memory");
    }
    app->pending_remote_result = res;
    ui_ev_push(&app->evq, UI_EV_REMOTE_DONE, j->srv.name, ok ? msg : (err[0] ? err : "SSH failed"), !ok);
    free(j);
    return nullptr;
}

static void start_remote_op(gui_app_t *app, int op, const fly_remote_server_t *srv, const char *arg, bool show_hidden) {
    if (!app) return;
    if (app->remote_busy) {
        snprintf(app->status_msg, sizeof(app->status_msg), "Remote is busy");
        return;
    }
    if ((op == 2 || op == 3 || op == 4 || op == 5 || op == 6 || op == 7) && !app->remote_conn) return;
    rem_job_t *j = calloc(1, sizeof(*j));
    if (!j) return;
    j->app = app;
    j->op = op;
    if (srv) j->srv = *srv;
    else snprintf(j->srv.name, sizeof(j->srv.name), "%s", app->remote_active_name);
    j->conn = app->remote_conn;
    if (arg) snprintf(j->arg, sizeof(j->arg), "%s", arg);
    j->show_hidden = show_hidden;
    app->remote_busy = true;
    app->remote_msg_ok = true;
    snprintf(app->remote_msg, sizeof(app->remote_msg), op == 0 ? "Testing SSH..." : "Running SSH...");
    if (pthread_create(&app->remote_worker, nullptr, remote_worker_main, j) == 0) {
        app->remote_worker_active = true;
    } else {
        free(j);
        app->remote_busy = false;
        app->remote_msg_ok = false;
        snprintf(app->remote_msg, sizeof(app->remote_msg), "Failed to start SSH thread");
    }
}

static void remote_disconnect_active(gui_app_t *app) {
    if (!app) return;
    if (app->remote_worker_active) {
        pthread_join(app->remote_worker, nullptr);
        app->remote_worker_active = false;
    }
    app->remote_busy = false;
    if (app->remote_conn) {
        fly_remote_disconnect(app->remote_conn);
        app->remote_conn = nullptr;
    }
    if (app->is_streaming && !app->worker_active && !app->shell_running) {
        app->is_streaming = false;
        fly_blocks_stop_running(&app->blocks);
    }
    app->remote_active_name[0] = '\0';
    memset(&app->remote_state, 0, sizeof(app->remote_state));
    free(app->remote_workspaces);
    app->remote_workspaces = nullptr;
    app->remote_ws_count = 0;
    free(app->remote_sessions);
    app->remote_sessions = nullptr;
    app->remote_session_count = 0;
    app->remote_approval_id[0] = '\0';
    if (app->rem_xray_cache) {
        fly_trace_turn_free(app->rem_xray_cache);
        free(app->rem_xray_cache);
        app->rem_xray_cache = nullptr;
    }
    app->rem_xray_sid[0] = '\0';
    app->rem_xray_total = 0;
    app->show_remote_dirs = false;
    fly_remote_dir_list_free(&app->remote_dirs);
    if (app->rt && app->rt->session.id[0]) load_session_blocks(app, app->rt->session.id);
    else clear_blocks_with_textures(app);
    snprintf(app->remote_msg, sizeof(app->remote_msg), "Disconnected");
    app->remote_msg_ok = true;
}

static void add_remote_server(gui_app_t *app) {
    if (!app || !app->rt) return;
    fly_remote_server_t srv = {};
    snprintf(srv.name, sizeof(srv.name), "%s", app->cfg_rem_name);
    snprintf(srv.host, sizeof(srv.host), "%s", app->cfg_rem_host);
    snprintf(srv.port, sizeof(srv.port), "%s", app->cfg_rem_port);
    snprintf(srv.fly_bin, sizeof(srv.fly_bin), "%s", app->cfg_rem_bin_len ? app->cfg_rem_bin : "fly");
    if (fly_runtime_remote_add(app->rt, &srv) != FLY_OK) {
        app->remote_msg_ok = false;
        snprintf(app->remote_msg, sizeof(app->remote_msg), "Invalid server (use name [a-z0-9_-], user@host, numeric port)");
        return;
    }
    (void)persist_config_toml(app->rt, app->rt->provider_buf, app->rt->model_buf, app->rt->base_url_buf);
    app->cfg_rem_name[0] = '\0'; app->cfg_rem_name_len = 0; app->cfg_rem_name_caret = 0;
    app->cfg_rem_host[0] = '\0'; app->cfg_rem_host_len = 0; app->cfg_rem_host_caret = 0;
    app->cfg_rem_port[0] = '\0'; app->cfg_rem_port_len = 0; app->cfg_rem_port_caret = 0;
    app->cfg_rem_bin[0] = '\0'; app->cfg_rem_bin_len = 0; app->cfg_rem_bin_caret = 0;
    app->remote_msg_ok = true;
    snprintf(app->remote_msg, sizeof(app->remote_msg), "Saved SSH server '%s'", srv.name);
    snprintf(app->status_msg, sizeof(app->status_msg), "Saved SSH server '%s'", srv.name);
}

static void save_config_modal(gui_app_t *app) {
    static const char *const k_provs[3] = { "anthropic", "openai-completions", "openai-responses" };
    const char *prov = k_provs[app->cfg_provider_idx % 3];
    const char *prof_name = app->cfg_name_len > 0 ? app->cfg_name : prov;
    if (fly_runtime_profile_upsert(app->rt, prof_name, prov, app->cfg_url, app->cfg_model,
                                   app->cfg_key_len > 0 ? app->cfg_key : nullptr) == FLY_OK) {
        const char *active_nm = app->rt->profiles[app->rt->profile_count - 1u].name;
        for (size_t i = 0; i < app->rt->profile_count; i++) {
            if (strcmp(app->rt->profiles[i].name, prof_name) == 0) {
                active_nm = app->rt->profiles[i].name;
                break;
            }
        }
        (void)fly_runtime_profile_set_aux(app->rt, active_nm, app->cfg_aux);
        (void)fly_runtime_profile_use(app->rt, active_nm);
    } else {
        (void)fly_runtime_set_model(app->rt, prov, app->cfg_model);
        snprintf(app->rt->base_url_buf, sizeof(app->rt->base_url_buf), "%s", app->cfg_url);
        app->rt->agent.config.model.base_url = app->rt->base_url_buf;
    }
    if (app->cfg_key_len > 0) {
        free(app->rt->api_key);
        app->rt->api_key = strdup(app->cfg_key);
        if (app->rt->store) {
            (void)fly_store_auth_set(app->rt->store, prof_name, "api_key", app->cfg_key);
        }
        app->cfg_key[0] = '\0';
        app->cfg_key_len = 0;
        app->cfg_key_caret = 0;
    }
    bool ok = persist_config_toml(app->rt, app->rt->provider_buf, app->rt->model_buf, app->rt->base_url_buf);
    if (app->drawer_mode == 3) app->show_drawer = false;
    app->focus = FOCUS_COMPOSER;
    caret_reset(app);
    snprintf(app->status_msg, sizeof(app->status_msg), ok ? "Saved %s" : "Save failed", prof_name);
}

static fly_export_fmt_t exp_fmt_from_idx(int idx) {
    if (idx == 1) return FLY_EXPORT_HTML;
    if (idx == 2) return FLY_EXPORT_JSON;
    if (idx == 3) return FLY_EXPORT_DOCX;
    return FLY_EXPORT_MARKDOWN;
}

static void exp_sync_extension(gui_app_t *app, int new_idx) {
    app->exp_fmt_idx = (new_idx >= 0 && new_idx < 4) ? new_idx : 0;
    const char *ext = fly_export_fmt_ext(exp_fmt_from_idx(app->exp_fmt_idx));
    char stem[240];
    snprintf(stem, sizeof(stem), "%s", app->exp_name);
    char *dot = strrchr(stem, '.');
    if (dot && (strcmp(dot, ".md") == 0 || strcmp(dot, ".markdown") == 0 ||
                strcmp(dot, ".html") == 0 || strcmp(dot, ".htm") == 0 ||
                strcmp(dot, ".json") == 0 || strcmp(dot, ".docx") == 0)) {
        *dot = '\0';
    }
    if (stem[0] == '\0') snprintf(stem, sizeof(stem), "session");
    snprintf(app->exp_name, sizeof(app->exp_name), "%s.%s", stem, ext);
    app->exp_name_len = strlen(app->exp_name);
    app->exp_name_caret = app->exp_name_len;
}

static void exp_set_dir_preset(gui_app_t *app, const char *subdir) {
    const char *home = getenv("HOME");
    if (!home || !home[0]) return;
    if (subdir && subdir[0]) snprintf(app->exp_dir, sizeof(app->exp_dir), "%s/%s", home, subdir);
    else snprintf(app->exp_dir, sizeof(app->exp_dir), "%s", home);
    app->exp_dir_len = strlen(app->exp_dir);
    app->exp_dir_caret = app->exp_dir_len;
    input_sel_clear(app);
}

static void save_last_workspace_dir(const char *dir) {
    const char *home = getenv("HOME");
    if (!home || !home[0] || !dir || !dir[0] || strcmp(dir, "/") == 0) return;
    char pdir[1024], pfile[1080];
    snprintf(pdir, sizeof(pdir), "%s/.fly", home);
    (void)mkdir(pdir, 0700);
    snprintf(pfile, sizeof(pfile), "%s/last_cwd", pdir);
    FILE *fp = fopen(pfile, "wb");
    if (!fp) return;
    fprintf(fp, "%s\n", dir);
    fclose(fp);
    (void)chmod(pfile, 0600);
}

static bool load_last_workspace_dir(char *out, size_t cap) {
    if (!out || cap < 2) return false;
    out[0] = '\0';
    const char *home = getenv("HOME");
    if (!home || !home[0]) return false;
    char pfile[1080];
    snprintf(pfile, sizeof(pfile), "%s/.fly/last_cwd", home);
    FILE *fp = fopen(pfile, "rb");
    if (!fp) return false;
    bool ok = fgets(out, (int)cap, fp) != nullptr;
    fclose(fp);
    if (!ok) return false;
    size_t n = strlen(out);
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r')) out[--n] = '\0';
    return n > 0 && strcmp(out, "/") != 0;
}

static void SDLCALL on_workspace_dir_picked(void *userdata, const char *const *filelist, int filter) {
    (void)filter;
    gui_app_t *app = (gui_app_t *)userdata;
    if (!app || !filelist || !filelist[0] || !filelist[0][0]) return;
    ui_ev_push(&app->evq, UI_EV_WORKSPACE_DIR, nullptr, filelist[0], false);
}

static void SDLCALL on_export_dir_picked(void *userdata, const char *const *filelist, int filter) {
    (void)filter;
    gui_app_t *app = (gui_app_t *)userdata;
    if (!app || !filelist || !filelist[0] || !filelist[0][0]) return;
    ui_ev_push(&app->evq, UI_EV_EXPORT_DIR, nullptr, filelist[0], false);
}

static void open_export_modal(gui_app_t *app, fly_export_fmt_t fmt) {
    app->exp_fmt_idx = (fmt == FLY_EXPORT_HTML) ? 1 : (fmt == FLY_EXPORT_JSON ? 2 : (fmt == FLY_EXPORT_DOCX ? 3 : 0));
    char def_path[1088] = { 0 };
    if (fly_export_default_path(app->rt->session.id, app->launch_cwd, fmt, def_path, sizeof(def_path))) {
        char *slash = strrchr(def_path, '/');
        if (slash) {
            *slash = '\0';
            snprintf(app->exp_dir, sizeof(app->exp_dir), "%s", def_path);
            snprintf(app->exp_name, sizeof(app->exp_name), "%s", slash + 1);
        }
    } else {
        snprintf(app->exp_dir, sizeof(app->exp_dir), ".");
        snprintf(app->exp_name, sizeof(app->exp_name), "session.%s", fly_export_fmt_ext(fmt));
    }
    app->exp_dir_len = strlen(app->exp_dir);
    app->exp_dir_caret = app->exp_dir_len;
    app->exp_name_len = strlen(app->exp_name);
    app->exp_name_caret = app->exp_name_len;

    app->show_export = true;
    app->show_palette = false;
    app->focus = FOCUS_EXP_NAME;
    /* Pre-select stem so typing immediately renames the file while keeping the extension. */
    char *dot = strrchr(app->exp_name, '.');
    if (dot && dot > app->exp_name) {
        app->input_sel_active = true;
        app->input_sel_focus = FOCUS_EXP_NAME;
        app->input_sel_anchor = 0;
        app->exp_name_caret = (size_t)(dot - app->exp_name);
    } else {
        input_sel_clear(app);
    }
    caret_reset(app);
}

static void save_export_modal(gui_app_t *app) {
    fly_export_fmt_t fmt = exp_fmt_from_idx(app->exp_fmt_idx);
    if (app->exp_name_len == 0) exp_sync_extension(app, app->exp_fmt_idx);
    /* Trim trailing slash on directory */
    while (app->exp_dir_len > 1 && app->exp_dir[app->exp_dir_len - 1] == '/') {
        app->exp_dir[--app->exp_dir_len] = '\0';
    }
    if (app->exp_dir_len == 0) {
        snprintf(app->exp_dir, sizeof(app->exp_dir), ".");
        app->exp_dir_len = 1;
    }
    char dir[1600], full_path[2048];
    typed_path(app, app->exp_dir, dir, sizeof(dir));
    (void)mkdir(dir, 0755);
    snprintf(full_path, sizeof(full_path), "%s/%s", strcmp(dir, "/") == 0 ? "" : dir, app->exp_name);

    fly_export_meta_t meta = {
        .session_id = app->rt->session.id,
        .session_name = app->rt->session.name,
        .provider = app->rt->provider_buf,
        .model = app->rt->model_buf,
    };
    size_t bytes = 0;
    char eerr[256] = { 0 };
    if (fly_export_write_file(&app->blocks, &meta, fmt, full_path, &bytes, eerr, sizeof(eerr))) {
        (void)fly_export_save_last_dir(dir);
        char msg[2200];
        snprintf(msg, sizeof(msg), "Exported **%s** (%zu bytes) to:\n`%s`",
                 fly_export_fmt_name(fmt), bytes, full_path);
        fly_blocks_push(&app->blocks, FLY_BLK_PROSE, "Export", msg, false);
        snprintf(app->status_msg, sizeof(app->status_msg), "Exported %s (%zu B)", fly_export_fmt_ext(fmt), bytes);
        app->show_export = false;
        app->focus = FOCUS_COMPOSER;
        input_sel_clear(app);
    } else {
        fly_blocks_push(&app->blocks, FLY_BLK_ERROR, "Export Failed", eerr[0] ? eerr : "Unknown error", false);
        snprintf(app->status_msg, sizeof(app->status_msg), "Export failed");
        app->show_export = false;
        app->focus = FOCUS_COMPOSER;
        input_sel_clear(app);
    }
    app->auto_scroll = true;
    caret_reset(app);
}

static uint32_t link_register(gui_app_t *app, bool is_url, const char *target) {
    if (!target || !target[0] || app->link_hit_count >= 256) return UINT32_MAX;
    uint32_t idx = (uint32_t)app->link_hit_count++;
    app->link_hits[idx].is_url = is_url;
    snprintf(app->link_hits[idx].target, sizeof(app->link_hits[idx].target), "%s", target);
    return idx;
}

#define FLY_PROSE_W 760.0f

/* Text colors must reach 4.5:1 on every surface they are drawn on; selftest_theme() checks it. */
static gui_theme_t gui_theme_for(bool warm, bool lt) {
    if (!warm && !lt) return (gui_theme_t){
        .bg = { 16, 18, 23, 255 }, .sidebar_bg = { 11, 13, 17, 255 }, .card = { 24, 28, 36, 255 }, .card_hi = { 33, 38, 49, 255 },
        .user_bg = { 24, 34, 52, 255 }, .err_bg = { 48, 22, 26, 255 }, .border = { 160, 178, 210, 34 },
        .accent = { 104, 180, 255, 255 }, .accent_bg = { 28, 48, 78, 255 },
        .green = { 96, 218, 160, 255 }, .amber = { 248, 192, 102, 255 }, .red = { 250, 122, 122, 255 },
        .text_hi = { 242, 246, 252, 255 }, .text_dim = { 152, 166, 188, 255 },
        .add_bg = { 22, 52, 39, 255 }, .del_bg = { 58, 26, 30, 255 }, .hunk_bg = { 24, 42, 66, 255 },
    };
    if (!warm) return (gui_theme_t){
        .bg = { 255, 255, 255, 255 }, .sidebar_bg = { 244, 246, 249, 255 }, .card = { 242, 244, 248, 255 }, .card_hi = { 232, 236, 243, 255 },
        .user_bg = { 236, 243, 252, 255 }, .err_bg = { 253, 236, 238, 255 }, .border = { 24, 36, 56, 28 },
        .accent = { 18, 86, 184, 255 }, .accent_bg = { 222, 235, 252, 255 },
        .green = { 12, 106, 68, 255 }, .amber = { 134, 76, 4, 255 }, .red = { 176, 34, 34, 255 },
        .text_hi = { 20, 24, 32, 255 }, .text_dim = { 82, 92, 108, 255 },
        .add_bg = { 226, 246, 235, 255 }, .del_bg = { 252, 230, 232, 255 }, .hunk_bg = { 226, 238, 252, 255 },
    };
    if (!lt) return (gui_theme_t){
        .bg = { 24, 23, 20, 255 }, .sidebar_bg = { 18, 17, 15, 255 }, .card = { 34, 32, 28, 255 }, .card_hi = { 44, 41, 36, 255 },
        .user_bg = { 44, 38, 30, 255 }, .err_bg = { 56, 26, 24, 255 }, .border = { 220, 200, 170, 34 },
        .accent = { 226, 146, 92, 255 }, .accent_bg = { 64, 42, 26, 255 },
        .green = { 132, 206, 148, 255 }, .amber = { 238, 186, 102, 255 }, .red = { 238, 120, 112, 255 },
        .text_hi = { 244, 238, 228, 255 }, .text_dim = { 168, 158, 144, 255 },
        .add_bg = { 30, 50, 34, 255 }, .del_bg = { 60, 28, 26, 255 }, .hunk_bg = { 52, 40, 28, 255 },
    };
    return (gui_theme_t){
        .bg = { 255, 255, 255, 255 }, .sidebar_bg = { 245, 243, 239, 255 }, .card = { 244, 242, 238, 255 }, .card_hi = { 234, 230, 223, 255 },
        .user_bg = { 242, 234, 222, 255 }, .err_bg = { 252, 235, 231, 255 }, .border = { 60, 48, 32, 28 },
        .accent = { 138, 62, 22, 255 }, .accent_bg = { 244, 227, 214, 255 },
        .green = { 20, 98, 60, 255 }, .amber = { 128, 74, 8, 255 }, .red = { 162, 38, 34, 255 },
        .text_hi = { 26, 24, 21, 255 }, .text_dim = { 92, 84, 74, 255 },
        .add_bg = { 228, 242, 226, 255 }, .del_bg = { 252, 230, 224, 255 }, .hunk_bg = { 244, 230, 214, 255 },
    };
}

/* Green only for success, amber for "needs you", red for failure, everything else quiet. */
static Clay_Color status_color(const gui_theme_t *th, const char *msg) {
    static const char *const k_bad[] = { "fail", "Fail", "rror", "Invalid", "Not compacted", "not saved", "Unknown", "Could not", "blocked" };
    static const char *const k_wait[] = { "Waiting for", "Wait for", " full", "Stop ", "Not pasted", "too long", "paused" };
    static const char *const k_good[] = { "OK", "Saved", "saved", "Committed", " done", "Exported", "Compacted", "restored", "undone", "Rebuilt" };
    for (size_t i = 0; i < sizeof(k_bad) / sizeof(k_bad[0]); i++) if (strstr(msg, k_bad[i])) return th->red;
    for (size_t i = 0; i < sizeof(k_wait) / sizeof(k_wait[0]); i++) if (strstr(msg, k_wait[i])) return th->amber;
    for (size_t i = 0; i < sizeof(k_good) / sizeof(k_good[0]); i++) if (strstr(msg, k_good[i])) return th->green;
    return th->text_dim;
}

typedef struct md_piece {
    fly_md_span_kind_t kind;
    const char        *ptr;
    size_t             len;
    float              w;
    uint16_t           font_id;
    uint16_t           font_size;
    uint32_t           link_id; /* UINT32_MAX if not clickable */
} md_piece_t;

static void emit_md_inline_sel(gui_app_t *app, uint32_t sel_block_id, const char *blk_base,
                               const char *text, size_t len,
                               uint16_t base_font, uint16_t font_size, float max_w, Clay_Color base_color) {
    if (len == 0) return;
    fly_md_span_t spans[64];
    size_t sc = fly_md_parse_inline(text, len, spans, 64);

    /* Fast path: single plain span uses cluster-safe multi-line wrap directly with selection tracking. */
    if (sc == 1 && spans[0].kind == FLY_MD_SPAN_TEXT) {
        size_t base_off = (blk_base && text >= blk_base) ? (size_t)(text - blk_base) : 0;
        emit_wrapped_text_sel(app, (blk_base ? sel_block_id : 0), base_off, text, len, base_font, font_size, max_w, base_color);
        return;
    }

    const Clay_Color c_link = app->th.accent, c_italic = base_color, c_strike = app->th.text_dim;

    /* Split spans into word pieces so mixed bold/code/Indic wraps naturally across lines. */
    md_piece_t pieces[256];
    size_t pcnt = 0;
    for (size_t i = 0; i < sc && pcnt < 256; i++) {
        fly_md_span_t *sp = &spans[i];
        uint16_t fid = base_font;
        uint16_t fsz = font_size;
        uint32_t lid = UINT32_MAX;
        bool is_u = false;
        char tgt[1024] = { 0 };
        if (sp->kind == FLY_MD_SPAN_BOLD) fid = FLY_FONT_UI_BOLD;
        else if (sp->kind == FLY_MD_SPAN_CODE) {
            fid = FLY_FONT_MONO;
            fsz = font_size > 2 ? (uint16_t)(font_size - 2) : font_size;
            if (fly_link_resolve_single(sp->ptr, sp->len, app->launch_cwd, &is_u, tgt, sizeof(tgt))) {
                lid = link_register(app, is_u, tgt);
            }
        } else if (sp->kind == FLY_MD_SPAN_LINK && sp->url && sp->url_len > 0) {
            if (fly_link_resolve_single(sp->url, sp->url_len, app->launch_cwd, &is_u, tgt, sizeof(tgt))) {
                lid = link_register(app, is_u, tgt);
            }
        }

        if (sp->kind == FLY_MD_SPAN_CODE) {
            const fly_shaped_line_t *sl = fly_text_shape(&app->te, sp->ptr, sp->len, fid, fsz);
            pieces[pcnt++] = (md_piece_t){ sp->kind, sp->ptr, sp->len, sl->width, fid, fsz, lid };
            continue;
        }
        size_t pos = 0;
        while (pos < sp->len && pcnt < 256) {
            size_t ws = pos;
            while (ws < sp->len && sp->ptr[ws] != ' ') ws++;
            while (ws < sp->len && sp->ptr[ws] == ' ') ws++;
            const fly_shaped_line_t *sl = fly_text_shape(&app->te, sp->ptr + pos, ws - pos, fid, fsz);
            /* Each word is its own element, so each needs its own ID or only one of them is clickable. */
            if (pos > 0 && lid != UINT32_MAX) lid = link_register(app, is_u, tgt);
            pieces[pcnt++] = (md_piece_t){ sp->kind, sp->ptr + pos, ws - pos, sl->width, fid, fsz, lid };
            pos = ws;
        }
    }

    size_t i = 0;
    while (i < pcnt) {
        size_t row_start = i;
        float row_w = 0.0f;
        while (i < pcnt) {
            if (i > row_start && row_w + pieces[i].w > max_w) break;
            row_w += pieces[i].w;
            i++;
        }
        /* Record selection geometry for mixed inline Markdown rows using source byte offsets. */
        uint32_t row_srec = UINT32_MAX;
        if (blk_base && sel_block_id != 0 && i > row_start) {
            const char *r0 = pieces[row_start].ptr;
            const char *r1 = pieces[i - 1].ptr + pieces[i - 1].len;
            if (r0 >= blk_base && r1 > r0) {
                row_srec = sel_record_line(app, sel_block_id,
                                           (size_t)(r0 - blk_base),
                                           (size_t)(r1 - blk_base),
                                           base_font, font_size);
            }
        }
        CLAY({
            .id = (row_srec != UINT32_MAX) ? CLAY_IDI("SelLn", row_srec) : CLAY_ID_LOCAL("MdRow"),
            .layout = {
                .layoutDirection = CLAY_LEFT_TO_RIGHT,
                .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) },
                .childAlignment = { .y = CLAY_ALIGN_Y_CENTER },
            },
        }) {
            for (size_t k = row_start; k < i; k++) {
                const md_piece_t *pc = &pieces[k];
                Clay_String cs = str_arena_put(&app->sarena, pc->ptr, pc->len);
                if (pc->kind == FLY_MD_SPAN_CODE && pc->link_id != UINT32_MAX) {
                    CLAY({
                        .id = CLAY_IDI("LinkHit", pc->link_id),
                        .border = { .color = c_link, .width = { 0, 0, 0, 1, 0 } },
                    }) {
                        CLAY_TEXT(cs, CLAY_TEXT_CONFIG({
                            .fontId = pc->font_id, .fontSize = pc->font_size,
                            .textColor = Clay_Hovered() ? app->th.text_hi : c_link,
                            .wrapMode = CLAY_TEXT_WRAP_NONE,
                        }));
                    }
                } else if (pc->kind == FLY_MD_SPAN_LINK && pc->link_id != UINT32_MAX) {
                    CLAY({
                        .id = CLAY_IDI("LinkHit", pc->link_id),
                        .border = { .color = c_link, .width = { 0, 0, 0, 1, 0 } },
                    }) {
                        CLAY_TEXT(cs, CLAY_TEXT_CONFIG({
                            .fontId = pc->font_id, .fontSize = pc->font_size,
                            .textColor = Clay_Hovered() ? app->th.text_hi : c_link,
                            .wrapMode = CLAY_TEXT_WRAP_NONE,
                        }));
                    }
                } else {
                    Clay_Color tc = base_color;
                    if (pc->kind == FLY_MD_SPAN_LINK) tc = c_link;
                    else if (pc->kind == FLY_MD_SPAN_ITALIC) tc = c_italic;
                    else if (pc->kind == FLY_MD_SPAN_STRIKE) tc = c_strike;
                    CLAY_TEXT(cs, CLAY_TEXT_CONFIG({ .fontId = pc->font_id, .fontSize = pc->font_size, .textColor = tc, .wrapMode = CLAY_TEXT_WRAP_NONE }));
                }
            }
        }
    }
}

static void emit_markdown_block(gui_app_t *app, uint32_t sel_block_id, const char *text, size_t len, float max_w) {
    if (!text || len == 0) return;
    #define emit_md_inline(A, T, L, F, S, W, C) emit_md_inline_sel((A), sel_block_id, text, (T), (L), (F), (S), (W), (C))
    const Clay_Color text_hi = app->th.text_hi, text_dim = app->th.text_dim, accent = app->th.accent;
    const float table_w = max_w;
    max_w = fminf(max_w, FLY_PROSE_W); /* long lines are hard to read; tables keep the full width */

    /* Split raw line slices */
    size_t lcap = 32, lcnt = 0;
    const char **lptrs = (const char **)malloc(lcap * sizeof(const char *));
    size_t *llens = (size_t *)malloc(lcap * sizeof(size_t));
    if (!lptrs || !llens) { free(lptrs); free(llens); return; }

    size_t pos = 0;
    while (pos <= len) {
        size_t nl = pos;
        while (nl < len && text[nl] != '\n') nl++;
        size_t ll = nl - pos;
        if (ll > 0 && text[pos + ll - 1] == '\r') ll--;
        if (lcnt == lcap) {
            lcap *= 2;
            lptrs = (const char **)realloc(lptrs, lcap * sizeof(const char *));
            llens = (size_t *)realloc(llens, lcap * sizeof(size_t));
        }
        lptrs[lcnt] = text + pos;
        llens[lcnt] = ll;
        lcnt++;
        if (nl >= len) break;
        pos = nl + 1;
    }

    size_t i = 0;
    while (i < lcnt) {
        /* Markdown Table: row + separator row */
        if (i + 1 < lcnt && memchr(lptrs[i], '|', llens[i]) != nullptr && fly_md_is_table_sep(lptrs[i + 1], llens[i + 1])) {
            const char *hcells[12];
            size_t hlens[12];
            size_t ncols = fly_md_split_table_row(lptrs[i], llens[i], hcells, hlens, 12);
            if (ncols > 0) {
                CLAY({
                    .layout = { .layoutDirection = CLAY_TOP_TO_BOTTOM, .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) } },
                    .cornerRadius = CLAY_CORNER_RADIUS(8),
                    .border = { .color = app->th.border, .width = { 1, 1, 1, 1, 0 } },
                }) {
                    /* Header */
                    CLAY({
                        .layout = { .layoutDirection = CLAY_LEFT_TO_RIGHT, .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) }, .padding = { 10, 10, 5, 5 } },
                        .backgroundColor = app->th.card_hi,
                    }) {
                        for (size_t c = 0; c < ncols; c++) {
                            CLAY({ .layout = { .layoutDirection = CLAY_TOP_TO_BOTTOM, .sizing = { CLAY_SIZING_PERCENT(1.0f / (float)ncols), CLAY_SIZING_FIT(0) } } }) {
                                emit_md_inline(app, hcells[c], hlens[c], FLY_FONT_UI_BOLD, 14, (table_w - 20.0f) / (float)ncols, text_hi);
                            }
                        }
                    }
                    i += 2;
                    size_t ridx = 0;
                    while (i < lcnt && memchr(lptrs[i], '|', llens[i]) != nullptr && llens[i] > 0) {
                        const char *cells[12];
                        size_t clens[12];
                        size_t nc = fly_md_split_table_row(lptrs[i], llens[i], cells, clens, 12);
                        CLAY({
                            .layout = { .layoutDirection = CLAY_LEFT_TO_RIGHT, .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) }, .padding = { 10, 10, 4, 4 } },
                            .backgroundColor = (ridx % 2 == 1) ? app->th.card : app->th.bg,
                        }) {
                            for (size_t c = 0; c < ncols; c++) {
                                CLAY({ .layout = { .layoutDirection = CLAY_TOP_TO_BOTTOM, .sizing = { CLAY_SIZING_PERCENT(1.0f / (float)ncols), CLAY_SIZING_FIT(0) } } }) {
                                    if (c < nc) emit_md_inline(app, cells[c], clens[c], FLY_FONT_UI, 14, (table_w - 20.0f) / (float)ncols, text_dim);
                                }
                            }
                        }
                        ridx++;
                        i++;
                    }
                }
                continue;
            }
        }

        if (llens[i] == 0) {
            CLAY({ .layout = { .sizing = { CLAY_SIZING_FIXED(1), CLAY_SIZING_FIXED(4) } } }) {}
            i++;
            continue;
        }

        fly_md_line_t ml = fly_md_classify_line(lptrs[i], llens[i]);
        switch (ml.kind) {
            case FLY_MD_RULE:
                CLAY({
                    .layout = { .sizing = { CLAY_SIZING_GROW(0, max_w), CLAY_SIZING_FIXED(1) } },
                    .backgroundColor = app->th.border,
                }) {}
                break;
            case FLY_MD_HEADING: {
                uint16_t hsz = (ml.level == 1) ? 20 : (ml.level == 2 ? 18 : (ml.level == 3 ? 16 : 15));
                CLAY({
                    .layout = {
                        .layoutDirection = CLAY_TOP_TO_BOTTOM,
                        .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) },
                        .padding = { 0, 0, ml.level <= 2 ? 4 : 2, ml.level <= 2 ? 2 : 0 },
                    },
                }) {
                    emit_md_inline(app, ml.text, ml.len, FLY_FONT_UI_BOLD, hsz, max_w, text_hi);
                }
                break;
            }
            case FLY_MD_QUOTE:
                CLAY({
                    .layout = {
                        .layoutDirection = CLAY_TOP_TO_BOTTOM,
                        .sizing = { CLAY_SIZING_GROW(0, max_w), CLAY_SIZING_FIT(0) },
                        .padding = { 10, 10, 4, 4 },
                    },
                    .backgroundColor = app->th.card,
                    .border = { .color = accent, .width = { 2, 0, 0, 0, 0 } },
                }) {
                    emit_md_inline(app, ml.text, ml.len, FLY_FONT_UI, 14, max_w - 22.0f, text_dim);
                }
                break;
            case FLY_MD_BULLET:
                CLAY({
                    .layout = {
                        .layoutDirection = CLAY_LEFT_TO_RIGHT,
                        .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) },
                        .padding = { (uint16_t)(6 + ml.level * 12), 0, 1, 1 },
                        .childGap = 6,
                    },
                }) {
                    CLAY_TEXT(CLAY_STRING("-"), CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 13, .textColor = accent }));
                    CLAY({ .layout = { .layoutDirection = CLAY_TOP_TO_BOTTOM, .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) } } }) {
                        emit_md_inline(app, ml.text, ml.len, FLY_FONT_UI, 15, max_w - 24.0f - (float)ml.level * 12.0f, text_hi);
                    }
                }
                break;
            case FLY_MD_ORDERED:
                CLAY({
                    .layout = {
                        .layoutDirection = CLAY_LEFT_TO_RIGHT,
                        .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) },
                        .padding = { (uint16_t)(6 + ml.level * 12), 0, 1, 1 },
                        .childGap = 6,
                    },
                }) {
                    CLAY_TEXT(str_arena_put(&app->sarena, ml.prefix, ml.prefix_len),
                              CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 13, .textColor = accent }));
                    CLAY({ .layout = { .layoutDirection = CLAY_TOP_TO_BOTTOM, .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) } } }) {
                        emit_md_inline(app, ml.text, ml.len, FLY_FONT_UI, 15, max_w - 30.0f - (float)ml.level * 12.0f, text_hi);
                    }
                }
                break;
            case FLY_MD_TASK:
                CLAY({
                    .layout = {
                        .layoutDirection = CLAY_LEFT_TO_RIGHT,
                        .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) },
                        .padding = { (uint16_t)(6 + ml.level * 12), 0, 2, 2 },
                        .childGap = 6,
                        .childAlignment = { .y = CLAY_ALIGN_Y_CENTER },
                    },
                }) {
                    emit_ui_icon(app, ml.checked ? FLY_ICON_CHECK : FLY_ICON_CIRCLE, 15.0f, ml.checked ? app->th.green : text_dim);
                    CLAY({ .layout = { .layoutDirection = CLAY_TOP_TO_BOTTOM, .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) } } }) {
                        emit_md_inline(app, ml.text, ml.len, FLY_FONT_UI, 15, max_w - 30.0f - (float)ml.level * 12.0f, ml.checked ? text_hi : text_dim);
                    }
                }
                break;
            default:
                emit_md_inline(app, ml.text, ml.len, FLY_FONT_UI, 15, max_w, text_hi);
                break;
        }
        i++;
    }

    #undef emit_md_inline
    free(lptrs);
    free(llens);
}

static void emit_code_lines(gui_app_t *app, const fly_ui_block_t *blk, float max_w) {
    if (!blk || !blk->text || blk->len == 0) return;
    fly_syntax_theme_t st;
    fly_syntax_resolve_theme(app->syntax_theme, app->theme_is_light, app->style_vibe == 1, &st);
    Clay_Color c_plain = { st.plain.r,   st.plain.g,   st.plain.b,   255 };
    Clay_Color c_kw    = { st.keyword.r, st.keyword.g, st.keyword.b, 255 };
    Clay_Color c_str   = { st.string.r,  st.string.g,  st.string.b,  255 };
    Clay_Color c_cmt   = { st.comment.r, st.comment.g, st.comment.b, 255 };
    Clay_Color c_num   = { st.number.r,  st.number.g,  st.number.b,  255 };
    Clay_Color c_pp    = { st.preproc.r, st.preproc.g, st.preproc.b, 255 };

    size_t pos = 0, line_no = 0;
    const size_t max_lines = blk->show_all_lines ? 100000u : 120u;
    bool truncated = false;

    while (pos < blk->len) {
        size_t nl = pos;
        while (nl < blk->len && blk->text[nl] != '\n') nl++;
        if (line_no >= max_lines) { truncated = true; break; }
        size_t ll = nl - pos;
        const char *ln = blk->text + pos;
        fly_tok_span_t toks[48];
        size_t tn = fly_syntax_tokenize_line(ln, ll, blk->title, toks, 48);
        uint32_t sid = sel_record_line(app, blk->id, pos, nl, FLY_FONT_MONO, 13);

        CLAY({
            .id = (sid != UINT32_MAX) ? CLAY_IDI("SelLn", sid) : (Clay_ElementId){ 0 },
            .layout = {
                .layoutDirection = CLAY_LEFT_TO_RIGHT,
                .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) },
                .childGap = 0,
            },
        }) {
            if (tn == 0) {
                CLAY({ .layout = { .sizing = { CLAY_SIZING_FIXED(1), CLAY_SIZING_FIXED(18) } } }) {}
            } else {
                for (size_t i = 0; i < tn; i++) {
                    Clay_Color tc = c_plain;
                    if (toks[i].kind == FLY_TOK_KEYWORD) tc = c_kw;
                    else if (toks[i].kind == FLY_TOK_STRING) tc = c_str;
                    else if (toks[i].kind == FLY_TOK_COMMENT) tc = c_cmt;
                    else if (toks[i].kind == FLY_TOK_NUMBER) tc = c_num;
                    else if (toks[i].kind == FLY_TOK_PREPROC) tc = c_pp;
                    Clay_String s = str_arena_put(&app->sarena, ln + toks[i].start, toks[i].end - toks[i].start);
                    CLAY_TEXT(s, CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 13, .textColor = tc }));
                }
            }
        }
        line_no++;
        if (nl >= blk->len) break;
        pos = nl + 1;
    }
    (void)max_w;
    if (truncated) {
        CLAY({
            .id = CLAY_IDI("ShowAllBtn", blk->id),
            .layout = { .padding = { 10, 10, 4, 4 } },
            .backgroundColor = app->th.accent_bg,
            .cornerRadius = CLAY_CORNER_RADIUS(5),
        }) {
            CLAY_TEXT(CLAY_STRING("Show all lines..."),
                      CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = app->th.accent }));
        }
    }
}

static void emit_diff_block(gui_app_t *app, fly_ui_block_t *blk, float max_w) {
    if (!blk || !blk->text || blk->len == 0) return;
    const Clay_Color c_add = app->th.green, c_del = app->th.red, c_hunk = app->th.accent, c_ctx = app->th.text_hi, dim = app->th.text_dim;
    const Clay_Color bg_add = app->th.add_bg, bg_del = app->th.del_bg, bg_hunk = app->th.hunk_bg, bg_none = { 0, 0, 0, 0 };

    if (blk->diff_split) {
        fly_diff_pair_t *pairs = nullptr;
        size_t pcnt = 0;
        fly_diff_build_split(blk->text, blk->len, &pairs, &pcnt);
        float half_w = (max_w - 40.0f) * 0.5f; /* gap and padding, plus a little so Clay never wraps a line again */
        for (size_t i = 0; i < pcnt; i++) {
            const fly_diff_pair_t *p = &pairs[i];
            if (p->is_hunk) {
                CLAY({
                    .layout = {
                        .layoutDirection = CLAY_LEFT_TO_RIGHT,
                        .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) },
                        .padding = { 8, 8, 3, 3 },
                        .childGap = 8,
                        .childAlignment = { .y = CLAY_ALIGN_Y_CENTER },
                    },
                    .backgroundColor = bg_hunk,
                    .cornerRadius = CLAY_CORNER_RADIUS(4),
                }) {
                    CLAY_TEXT(str_arena_put(&app->sarena, p->left_ptr, p->left_len),
                              CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = c_hunk }));
                    CLAY({ .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(1) } } }) {}
                    if (p->hunk_idx >= 0 && p->hunk_idx < 32) {
                        int8_t hs = blk->hunk_state[p->hunk_idx];
                        const char *st = (hs == 1) ? "Accepted" : (hs == -1 ? "Rejected" : "Accept");
                        CLAY({ .id = CLAY_IDI("HunkAcc", blk->id * 64u + (uint32_t)p->hunk_idx),
                               .layout = { .padding = { 9, 9, 4, 4 } },
                               .backgroundColor = (hs == 1) ? bg_add : bg_none,
                               .cornerRadius = CLAY_CORNER_RADIUS(4) }) {
                            CLAY_TEXT(str_arena_cstr(&app->sarena, st),
                                      CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = (hs == -1) ? dim : c_add }));
                        }
                        CLAY({ .id = CLAY_IDI("HunkRej", blk->id * 64u + (uint32_t)p->hunk_idx),
                               .layout = { .padding = { 9, 9, 4, 4 } },
                               .backgroundColor = (hs == -1) ? bg_del : bg_none,
                               .cornerRadius = CLAY_CORNER_RADIUS(4) }) {
                            CLAY_TEXT(CLAY_STRING("Reject"),
                                      CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = (hs == 1) ? dim : c_del }));
                        }
                    }
                }
            } else {
                CLAY({ .layout = { .layoutDirection = CLAY_LEFT_TO_RIGHT, .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) }, .childGap = 6 } }) {
                    CLAY({
                        .layout = { .layoutDirection = CLAY_TOP_TO_BOTTOM, .sizing = { CLAY_SIZING_PERCENT(0.5f), CLAY_SIZING_FIT(0) }, .padding = { 5, 5, 2, 2 } },
                        .backgroundColor = (p->left_kind == FLY_DIFF_DEL) ? bg_del : bg_none,
                        .cornerRadius = CLAY_CORNER_RADIUS(3),
                    }) {
                        if (p->left_ptr && p->left_len > 0) {
                            emit_wrapped_text(app, p->left_ptr, p->left_len, FLY_FONT_MONO, 12, half_w,
                                              (p->left_kind == FLY_DIFF_DEL) ? c_del : c_ctx);
                        }
                    }
                    CLAY({
                        .layout = { .layoutDirection = CLAY_TOP_TO_BOTTOM, .sizing = { CLAY_SIZING_PERCENT(0.5f), CLAY_SIZING_FIT(0) }, .padding = { 5, 5, 2, 2 } },
                        .backgroundColor = (p->right_kind == FLY_DIFF_ADD) ? bg_add : bg_none,
                        .cornerRadius = CLAY_CORNER_RADIUS(3),
                    }) {
                        if (p->right_ptr && p->right_len > 0) {
                            emit_wrapped_text(app, p->right_ptr, p->right_len, FLY_FONT_MONO, 12, half_w,
                                              (p->right_kind == FLY_DIFF_ADD) ? c_add : c_ctx);
                        }
                    }
                }
            }
        }
        free(pairs);
        return;
    }

    size_t pos = 0;
    int hunk_idx = -1;
    while (pos < blk->len) {
        size_t nl = pos;
        while (nl < blk->len && blk->text[nl] != '\n') nl++;
        size_t ll = nl - pos;
        const char *ln = blk->text + pos;

        if (ll >= 2 && ln[0] == '@' && ln[1] == '@') {
            hunk_idx++;
            CLAY({
                .layout = {
                    .layoutDirection = CLAY_LEFT_TO_RIGHT,
                    .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) },
                    .padding = { 8, 8, 3, 3 },
                    .childGap = 8,
                    .childAlignment = { .y = CLAY_ALIGN_Y_CENTER },
                },
                .backgroundColor = bg_hunk,
                .cornerRadius = CLAY_CORNER_RADIUS(4),
            }) {
                CLAY_TEXT(str_arena_put(&app->sarena, ln, ll),
                          CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = c_hunk }));
                CLAY({ .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(1) } } }) {}
                if (hunk_idx >= 0 && hunk_idx < 32) {
                    int8_t hs = blk->hunk_state[hunk_idx];
                    CLAY({ .id = CLAY_IDI("HunkAcc", blk->id * 64u + (uint32_t)hunk_idx),
                           .layout = { .padding = { 9, 9, 4, 4 } },
                           .backgroundColor = (hs == 1) ? bg_add : bg_none,
                           .cornerRadius = CLAY_CORNER_RADIUS(4) }) {
                        CLAY_TEXT(str_arena_cstr(&app->sarena, hs == 1 ? "Accepted" : "Accept"),
                                  CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = (hs == -1) ? dim : c_add }));
                    }
                    CLAY({ .id = CLAY_IDI("HunkRej", blk->id * 64u + (uint32_t)hunk_idx),
                           .layout = { .padding = { 9, 9, 4, 4 } },
                           .backgroundColor = (hs == -1) ? bg_del : bg_none,
                           .cornerRadius = CLAY_CORNER_RADIUS(4) }) {
                        CLAY_TEXT(str_arena_cstr(&app->sarena, hs == -1 ? "Rejected" : "Reject"),
                                  CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = (hs == 1) ? dim : c_del }));
                    }
                }
            }
        } else {
            Clay_Color tc = c_ctx, bg = bg_none;
            if (ll >= 1 && ln[0] == '+' && (ll < 2 || ln[1] != '+')) { tc = c_add; bg = bg_add; }
            else if (ll >= 1 && ln[0] == '-' && (ll < 2 || ln[1] != '-')) { tc = c_del; bg = bg_del; }
            CLAY({
                .layout = { .layoutDirection = CLAY_TOP_TO_BOTTOM, .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) }, .padding = { 6, 6, 2, 2 } },
                .backgroundColor = bg,
                .cornerRadius = CLAY_CORNER_RADIUS(3),
            }) {
                emit_wrapped_text(app, ln, ll, FLY_FONT_MONO, 13, max_w - 12.0f, tc);
            }
        }
        if (nl >= blk->len) break;
        pos = nl + 1;
    }
}

void emit_diff_lines(gui_app_t *app, const char *text, size_t len, float max_w) {
    const Clay_Color c_add = app->th.green, c_del = app->th.red, c_hunk = app->th.accent, c_ctx = app->th.text_hi;
    const Clay_Color bg_add = app->th.add_bg, bg_del = app->th.del_bg, bg_hunk = app->th.hunk_bg, bg_none = { 0, 0, 0, 0 };

    size_t pos = 0;
    uint32_t row_idx = 0;
    while (pos < len) {
        size_t nl = pos;
        while (nl < len && text[nl] != '\n') nl++;
        size_t ll = nl - pos;
        const char *ln = text + pos;

        Clay_Color tc = c_ctx;
        Clay_Color bg = bg_none;
        if (ll >= 2 && ln[0] == '@' && ln[1] == '@') { tc = c_hunk; bg = bg_hunk; }
        else if (ll >= 1 && ln[0] == '+' && (ll < 2 || ln[1] != '+')) { tc = c_add; bg = bg_add; }
        else if (ll >= 1 && ln[0] == '-' && (ll < 2 || ln[1] != '-')) { tc = c_del; bg = bg_del; }

        CLAY({
            .layout = {
                .layoutDirection = CLAY_TOP_TO_BOTTOM,
                .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) },
                .padding = { 6, 6, 2, 2 },
            },
            .backgroundColor = bg,
            .cornerRadius = CLAY_CORNER_RADIUS(3),
        }) {
            emit_wrapped_text(app, ln, ll, FLY_FONT_MONO, 13, max_w - 12.0f, tc);
        }
        (void)row_idx;
        row_idx++;
        if (nl >= len) break;
        pos = nl + 1;
    }
}

static Clay_Color widget_tone_color(const gui_theme_t *th, const char *tone, Clay_Color def_c) {
    if (!tone || tone[0] == '\0') return def_c;
    if (strcmp(tone, "accent") == 0) return th->accent;
    if (strcmp(tone, "green") == 0)  return th->green;
    if (strcmp(tone, "amber") == 0)  return th->amber;
    if (strcmp(tone, "red") == 0)    return th->red;
    if (strcmp(tone, "dim") == 0)    return th->text_dim;
    return def_c;
}

void emit_widget_node(gui_app_t *app, uint32_t blk_id, fly_widget_node_t *wn, float max_w) {
    if (!wn) return;
    const Clay_Color bg = app->th.bg, card_hi = app->th.card_hi, border = app->th.border, accent = app->th.accent;
    const Clay_Color accent_bg = app->th.accent_bg, green = app->th.green, text_hi = app->th.text_hi, text_dim = app->th.text_dim;
    uint32_t id_base = blk_id * 1000u + wn->uid;

    switch (wn->kind) {
        case FLY_W_CARD:
        case FLY_W_COL:
            CLAY({
                .layout = {
                    .layoutDirection = CLAY_TOP_TO_BOTTOM,
                    .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) },
                    .childGap = 10,
                },
            }) {
                for (size_t i = 0; i < wn->child_count; i++) emit_widget_node(app, blk_id, wn->children[i], max_w);
            }
            break;
        case FLY_W_ROW:
            CLAY({
                .layout = {
                    .layoutDirection = CLAY_LEFT_TO_RIGHT,
                    .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) },
                    .childGap = 10,
                    .childAlignment = { .y = CLAY_ALIGN_Y_CENTER },
                },
            }) {
                for (size_t i = 0; i < wn->child_count; i++) emit_widget_node(app, blk_id, wn->children[i], max_w * 0.5f);
            }
            break;
        case FLY_W_TABS: {
            CLAY({
                .layout = {
                    .layoutDirection = CLAY_TOP_TO_BOTTOM,
                    .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) },
                    .childGap = 10,
                },
            }) {
                CLAY({ .layout = { .layoutDirection = CLAY_LEFT_TO_RIGHT, .childGap = 6 } }) {
                    for (size_t i = 0; i < wn->option_count; i++) {
                        bool act = (wn->int_val == (int)i);
                        CLAY({
                            .id = CLAY_IDI("WOpt", id_base * 16u + (uint32_t)i),
                            .layout = { .padding = { 12, 12, 6, 6 } },
                            .backgroundColor = act ? accent_bg : (Clay_Hovered() ? card_hi : bg),
                            .cornerRadius = CLAY_CORNER_RADIUS(6),
                            .border = { .color = act ? accent : border, .width = { 1, 1, 1, 1, 0 } },
                        }) {
                            CLAY_TEXT(str_arena_cstr(&app->sarena, wn->options[i]),
                                      CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI, .fontSize = 13, .textColor = act ? text_hi : text_dim }));
                        }
                    }
                }
                if (wn->int_val >= 0 && (size_t)wn->int_val < wn->child_count) {
                    emit_widget_node(app, blk_id, wn->children[wn->int_val], max_w);
                }
            }
            break;
        }
        case FLY_W_HEADING:
            CLAY({ .layout = { .layoutDirection = CLAY_TOP_TO_BOTTOM } }) {
                emit_wrapped_text(app, wn->label, strlen(wn->label), FLY_FONT_UI, 15, max_w, widget_tone_color(&app->th, wn->tone, accent));
            }
            break;
        case FLY_W_TEXT:
            CLAY({ .layout = { .layoutDirection = CLAY_TOP_TO_BOTTOM } }) {
                emit_wrapped_text(app, wn->label, strlen(wn->label), FLY_FONT_UI, 14, max_w, widget_tone_color(&app->th, wn->tone, text_hi));
            }
            break;
        case FLY_W_BADGE: {
            Clay_Color tc = widget_tone_color(&app->th, wn->tone, green);
            CLAY({
                .layout = { .padding = { 10, 10, 4, 4 } },
                .backgroundColor = bg,
                .cornerRadius = CLAY_CORNER_RADIUS(6),
                .border = { .color = tc, .width = { 1, 1, 1, 1, 0 } },
            }) {
                CLAY_TEXT(str_arena_cstr(&app->sarena, wn->label),
                          CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = tc }));
            }
            break;
        }
        case FLY_W_BUTTON: {
            Clay_Color tc = widget_tone_color(&app->th, wn->tone, accent);
            CLAY({
                .id = CLAY_IDI("WNode", id_base),
                .layout = { .padding = { 14, 14, 7, 7 } },
                .backgroundColor = Clay_Hovered() ? accent_bg : card_hi,
                .cornerRadius = CLAY_CORNER_RADIUS(7),
                .border = { .color = tc, .width = { 1, 1, 1, 1, 0 } },
            }) {
                CLAY_TEXT(str_arena_cstr(&app->sarena, wn->label),
                          CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI, .fontSize = 13, .textColor = text_hi }));
            }
            break;
        }
        case FLY_W_TOGGLE: {
            CLAY({
                .id = CLAY_IDI("WNode", id_base),
                .layout = {
                    .layoutDirection = CLAY_LEFT_TO_RIGHT,
                    .childGap = 8,
                    .childAlignment = { .y = CLAY_ALIGN_Y_CENTER },
                    .padding = { 4, 4, 3, 3 },
                },
            }) {
                CLAY({
                    .layout = {
                        .sizing = { CLAY_SIZING_FIXED(38), CLAY_SIZING_FIXED(20) },
                        .padding = { 2, 2, 2, 2 },
                        .childAlignment = { .x = wn->bool_val ? CLAY_ALIGN_X_RIGHT : CLAY_ALIGN_X_LEFT, .y = CLAY_ALIGN_Y_CENTER },
                    },
                    .backgroundColor = wn->bool_val ? app->th.add_bg : bg,
                    .cornerRadius = CLAY_CORNER_RADIUS(10),
                    .border = { .color = wn->bool_val ? green : border, .width = { 1, 1, 1, 1, 0 } },
                }) {
                    CLAY({
                        .layout = { .sizing = { CLAY_SIZING_FIXED(14), CLAY_SIZING_FIXED(14) } },
                        .backgroundColor = wn->bool_val ? green : text_dim,
                        .cornerRadius = CLAY_CORNER_RADIUS(7),
                    }) {}
                }
                CLAY_TEXT(str_arena_cstr(&app->sarena, wn->label),
                          CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI, .fontSize = 13, .textColor = text_hi }));
            }
            break;
        }
        case FLY_W_CHECKBOX: {
            CLAY({
                .id = CLAY_IDI("WNode", id_base),
                .layout = {
                    .layoutDirection = CLAY_LEFT_TO_RIGHT,
                    .childGap = 8,
                    .childAlignment = { .y = CLAY_ALIGN_Y_CENTER },
                    .padding = { 4, 4, 3, 3 },
                },
            }) {
                CLAY({
                    .layout = {
                        .sizing = { CLAY_SIZING_FIXED(18), CLAY_SIZING_FIXED(18) },
                        .childAlignment = { .x = CLAY_ALIGN_X_CENTER, .y = CLAY_ALIGN_Y_CENTER },
                    },
                    .backgroundColor = wn->bool_val ? accent_bg : bg,
                    .cornerRadius = CLAY_CORNER_RADIUS(4),
                    .border = { .color = wn->bool_val ? accent : border, .width = { 1, 1, 1, 1, 0 } },
                }) {
                    if (wn->bool_val) {
                        emit_ui_icon(app, FLY_ICON_CHECK, 13.0f, accent);
                    }
                }
                CLAY_TEXT(str_arena_cstr(&app->sarena, wn->label),
                          CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI, .fontSize = 13, .textColor = text_hi }));
            }
            break;
        }
        case FLY_W_SLIDER: {
            float norm = (float)((wn->num_val - wn->min_val) / (wn->max_val - wn->min_val));
            if (norm < 0.0f) norm = 0.0f;
            if (norm > 1.0f) norm = 1.0f;
            float track_w = 240.0f;
            char valbuf[48];
            snprintf(valbuf, sizeof(valbuf), "%.4g", wn->num_val);
            CLAY({
                .layout = {
                    .layoutDirection = CLAY_LEFT_TO_RIGHT,
                    .childGap = 12,
                    .childAlignment = { .y = CLAY_ALIGN_Y_CENTER },
                },
            }) {
                CLAY({ .layout = { .sizing = { CLAY_SIZING_FIXED(120), CLAY_SIZING_FIT(0) } } }) {
                    CLAY_TEXT(str_arena_cstr(&app->sarena, wn->label),
                              CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI, .fontSize = 13, .textColor = text_dim }));
                }
                CLAY({
                    .id = CLAY_IDI("WNode", id_base),
                    .layout = {
                        .sizing = { CLAY_SIZING_FIXED(track_w), CLAY_SIZING_FIXED(18) },
                        .childAlignment = { .y = CLAY_ALIGN_Y_CENTER },
                    },
                    .backgroundColor = bg,
                    .cornerRadius = CLAY_CORNER_RADIUS(9),
                    .border = { .color = border, .width = { 1, 1, 1, 1, 0 } },
                }) {
                    CLAY({
                        .layout = { .sizing = { CLAY_SIZING_FIXED(fmaxf(10.0f, track_w * norm)), CLAY_SIZING_FIXED(14) } },
                        .backgroundColor = accent,
                        .cornerRadius = CLAY_CORNER_RADIUS(7),
                    }) {}
                }
                CLAY_TEXT(str_arena_cstr(&app->sarena, valbuf),
                          CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = accent }));
            }
            break;
        }
        case FLY_W_CHOICE: {
            CLAY({
                .layout = {
                    .layoutDirection = CLAY_LEFT_TO_RIGHT,
                    .childGap = 8,
                    .childAlignment = { .y = CLAY_ALIGN_Y_CENTER },
                },
            }) {
                if (wn->label[0]) {
                    CLAY_TEXT(str_arena_cstr(&app->sarena, wn->label),
                              CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI, .fontSize = 13, .textColor = text_dim }));
                }
                for (size_t i = 0; i < wn->option_count; i++) {
                    bool act = (wn->int_val == (int)i);
                    CLAY({
                        .id = CLAY_IDI("WOpt", id_base * 16u + (uint32_t)i),
                        .layout = { .padding = { 10, 10, 5, 5 } },
                        .backgroundColor = act ? accent_bg : (Clay_Hovered() ? card_hi : bg),
                        .cornerRadius = CLAY_CORNER_RADIUS(6),
                        .border = { .color = act ? accent : border, .width = { 1, 1, 1, 1, 0 } },
                    }) {
                        CLAY_TEXT(str_arena_cstr(&app->sarena, wn->options[i]),
                                  CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = act ? text_hi : text_dim }));
                    }
                }
            }
            break;
        }
        case FLY_W_SPARKLINE: {
            if (g_blk_viz_tag_count < 64 && wn->vals && wn->val_count >= 2) {
                fly_viz_tag_t *vt = &g_blk_viz_tags[g_blk_viz_tag_count++];
                vt->kind = VIZ_WIDGET_SPARK;
                vt->ptr = wn;
                CLAY({
                    .layout = { .layoutDirection = CLAY_TOP_TO_BOTTOM, .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) }, .childGap = 4 },
                }) {
                    if (wn->label[0]) {
                        CLAY_TEXT(str_arena_cstr(&app->sarena, wn->label),
                                  CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = text_dim }));
                    }
                    CLAY({
                        .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(42) } },
                        .backgroundColor = bg,
                        .cornerRadius = CLAY_CORNER_RADIUS(6),
                        .custom = { .customData = vt },
                    }) {}
                }
            }
            break;
        }
        default:
            break;
    }
}

static float composer_wrap_width(const gui_app_t *app);
#define FLY_COMPOSER_PAD_X 28.0f /* leaves room for the prompt mark */

static void draw_caret_overlay(gui_app_t *app) {
    if (!app->window_focused) return;
    if (app->show_drawer && app->drawer_max && app->focus == FOCUS_COMPOSER) return;

    Clay_ElementId box_id = CLAY_ID("ComposerBox");
    const char *text = app->input_buf;
    size_t text_len = app->input_len;
    size_t caret = app->input_caret;
    float pad_x = FLY_COMPOSER_PAD_X, pad_y = 7.0f;
    uint16_t font_size = 14;
    bool multiline = true;
    uint16_t c_font_id = FLY_FONT_MONO;
    float max_w = composer_wrap_width(app);

    if (app->focus == FOCUS_RENAME) {
        box_id = CLAY_ID("RenameInput");
        text = app->rename_buf;
        text_len = app->rename_len;
        caret = app->rename_caret;
        pad_x = 10.0f; pad_y = 6.0f;
        font_size = 13;
        multiline = false;
    } else if (app->show_export) {
        if (app->focus == FOCUS_EXP_DIR) {
            box_id = CLAY_ID("ExpDir"); text = app->exp_dir; text_len = app->exp_dir_len; caret = app->exp_dir_caret;
            pad_x = 10.0f; pad_y = 6.0f; font_size = 13; multiline = false;
        } else {
            box_id = CLAY_ID("ExpName"); text = app->exp_name; text_len = app->exp_name_len; caret = app->exp_name_caret;
            pad_x = 10.0f; pad_y = 6.0f; font_size = 13; multiline = false;
        }
    } else if (focus_is_settings(app)) {
        if (app->focus == FOCUS_CFG_NAME) {
            box_id = CLAY_ID("CfgName"); text = app->cfg_name; text_len = app->cfg_name_len; caret = app->cfg_name_caret;
            pad_x = 12.0f; pad_y = 8.0f; font_size = 13; multiline = false;
        } else if (app->focus == FOCUS_CFG_AUX) {
            box_id = CLAY_ID("CfgAux"); text = app->cfg_aux; text_len = app->cfg_aux_len; caret = app->cfg_aux_caret;
            pad_x = 12.0f; pad_y = 8.0f; font_size = 13; multiline = false;
        } else if (app->focus == FOCUS_CFG_MCP) {
            box_id = CLAY_ID("CfgMcpCmd"); text = app->cfg_mcp_cmd; text_len = app->cfg_mcp_cmd_len; caret = app->cfg_mcp_cmd_caret;
            pad_x = 12.0f; pad_y = 8.0f; font_size = 13; multiline = false;
        } else if (app->focus == FOCUS_CFG_REM_NAME) {
            box_id = CLAY_ID("CfgRemName"); text = app->cfg_rem_name; text_len = app->cfg_rem_name_len; caret = app->cfg_rem_name_caret;
            pad_x = 10.0f; pad_y = 8.0f; font_size = 13; multiline = false;
        } else if (app->focus == FOCUS_CFG_REM_HOST) {
            box_id = CLAY_ID("CfgRemHost"); text = app->cfg_rem_host; text_len = app->cfg_rem_host_len; caret = app->cfg_rem_host_caret;
            pad_x = 10.0f; pad_y = 8.0f; font_size = 13; multiline = false;
        } else if (app->focus == FOCUS_CFG_REM_PORT) {
            box_id = CLAY_ID("CfgRemPort"); text = app->cfg_rem_port; text_len = app->cfg_rem_port_len; caret = app->cfg_rem_port_caret;
            pad_x = 10.0f; pad_y = 8.0f; font_size = 13; multiline = false;
        } else if (app->focus == FOCUS_CFG_REM_BIN) {
            box_id = CLAY_ID("CfgRemBin"); text = app->cfg_rem_bin; text_len = app->cfg_rem_bin_len; caret = app->cfg_rem_bin_caret;
            pad_x = 10.0f; pad_y = 8.0f; font_size = 13; multiline = false;
        } else if (app->focus == FOCUS_CFG_MODEL) {
            box_id = CLAY_ID("CfgModel"); text = app->cfg_model; text_len = app->cfg_model_len; caret = app->cfg_model_caret;
            pad_x = 12.0f; pad_y = 8.0f; font_size = 13; multiline = false;
        } else if (app->focus == FOCUS_CFG_URL) {
            box_id = CLAY_ID("CfgUrl"); text = app->cfg_url; text_len = app->cfg_url_len; caret = app->cfg_url_caret;
            pad_x = 12.0f; pad_y = 8.0f; font_size = 13; multiline = false;
        } else if (app->focus == FOCUS_CFG_KEY) {
            box_id = CLAY_ID("CfgKey");
            /* Key is masked with bullets — compute caret x against masked dots */
            static char dots[260];
            size_t dn = app->cfg_key_len < 255 ? app->cfg_key_len : 255;
            memset(dots, '*', dn); dots[dn] = '\0';
            text = dots; text_len = dn; caret = app->cfg_key_caret <= dn ? app->cfg_key_caret : dn;
            pad_x = 12.0f; pad_y = 8.0f; font_size = 13; multiline = false;
        }
    } else if (app->show_models) {
        box_id = CLAY_ID("ModelsInput");
        text = app->models_filter;
        text_len = app->models_filter_len;
        caret = app->models_filter_caret;
        pad_x = 12.0f; pad_y = 7.0f;
        font_size = 13;
        multiline = false;
    } else if (app->show_palette) {
        box_id = CLAY_ID("PaletteInput");
        text = app->palette_buf;
        text_len = app->palette_len;
        caret = app->palette_caret;
        pad_x = 12.0f; pad_y = 8.0f;
        font_size = 14;
        multiline = false;
    } else if (app->focus == FOCUS_FIND) {
        box_id = CLAY_ID("FindInput");
        text = app->find.query;
        text_len = app->find.query_len;
        caret = app->find.query_caret;
        pad_x = 8.0f; pad_y = 4.0f;
        font_size = 12;
        multiline = false;
    } else if (app->focus == FOCUS_GIT_COMMIT) {
        box_id = CLAY_ID("GitCommitInput");
        text = app->git_commit_buf;
        text_len = app->git_commit_len;
        caret = app->git_commit_caret;
        pad_x = 8.0f; pad_y = 4.0f;
        font_size = 11;
        multiline = false;
    }

    Clay_ElementData ed = Clay_GetElementData(box_id);
    if (!ed.found) return;
    if (caret > text_len) caret = text_len;

    /* Render input selection highlight (Cmd+A / Shift+arrows) even during caret blink-off. */
    if (app->input_sel_active && app->input_sel_focus == app->focus && text_len > 0) {
        size_t anc = app->input_sel_anchor <= text_len ? app->input_sel_anchor : text_len;
        size_t s0 = anc < caret ? anc : caret;
        size_t s1 = anc > caret ? anc : caret;
        if (s1 > s0) {
            fly_rgba_t hl = { 0.28f, 0.58f, 0.98f, 0.34f };
            fly_rgba_t no = { 0, 0, 0, 0 };
            if (multiline) {
                if (max_w < 120.0f) max_w = 120.0f;
                fly_wrapped_line_t *lines = nullptr;
                size_t count = 0;
                fly_text_wrap(&app->te, text, text_len, c_font_id, font_size, max_w, &lines, &count);
                float min_y = ed.boundingBox.y + 4.0f;
                float max_y = ed.boundingBox.y + ed.boundingBox.height - 4.0f;
                for (size_t i = 0; i < count; i++) {
                    if (lines[i].end <= s0 || lines[i].start >= s1) continue;
                    size_t a = s0 > lines[i].start ? (s0 - lines[i].start) : 0;
                    size_t b = s1 < lines[i].end ? (s1 - lines[i].start) : (lines[i].end - lines[i].start);
                    const fly_shaped_line_t *sl = fly_text_shape(&app->te, text + lines[i].start, lines[i].end - lines[i].start, c_font_id, font_size);
                    float x0 = ed.boundingBox.x + pad_x + fly_text_caret_x(sl, a);
                    float x1 = ed.boundingBox.x + pad_x + fly_text_caret_x(sl, b);
                    float y0 = ed.boundingBox.y + pad_y + (float)i * sl->line_height - app->composer_scroll_y;
                    float y1 = y0 + sl->line_height;
                    if (y1 <= min_y || y0 >= max_y) continue;
                    if (y0 < min_y) y0 = min_y;
                    if (y1 > max_y) y1 = max_y;
                    if (x1 > x0) fly_gpu_push_box(&app->gpu, x0, y0, x1 - x0, y1 - y0, 2, 2, 2, 2, hl, no, 0, 0, 0, 0);
                }
                free(lines);
            } else {
                const fly_shaped_line_t *sl = fly_text_shape(&app->te, text, text_len, FLY_FONT_UI, font_size);
                float x0 = ed.boundingBox.x + pad_x + fly_text_caret_x(sl, s0);
                float x1 = ed.boundingBox.x + pad_x + fly_text_caret_x(sl, s1);
                float h = sl->line_height - 2.0f;
                float y0 = ed.boundingBox.y + (ed.boundingBox.height - h) * 0.5f;
                if (x1 > x0) fly_gpu_push_box(&app->gpu, x0, y0, x1 - x0, h, 2, 2, 2, 2, hl, no, 0, 0, 0, 0);
            }
        }
    }

    if (!app->caret_visible) return;

    float cx = ed.boundingBox.x + pad_x;
    float cy = ed.boundingBox.y + pad_y;
    float ch = (float)font_size + 5.0f;

    if (text_len > 0) {
        if (multiline) {
            if (max_w < 120.0f) max_w = 120.0f;
            fly_wrapped_line_t *lines = nullptr;
            size_t count = 0;
            fly_text_wrap(&app->te, text, text_len, c_font_id, font_size, max_w, &lines, &count);
            size_t target_row = 0;
            size_t row_start = 0, row_end = text_len;
            for (size_t i = 0; i < count; i++) {
                if (caret >= lines[i].start && caret <= lines[i].end) {
                    target_row = i;
                    row_start = lines[i].start;
                    row_end = lines[i].end;
                    break;
                }
                if (caret > lines[i].end) {
                    target_row = i;
                    row_start = lines[i].start;
                    row_end = lines[i].end;
                }
            }
            const fly_shaped_line_t *sl = fly_text_shape(&app->te, text + row_start, row_end - row_start, c_font_id, font_size);
            size_t rel = (caret >= row_start) ? (caret - row_start) : 0;
            if (rel > row_end - row_start) rel = row_end - row_start;
            cx = ed.boundingBox.x + pad_x + fly_text_caret_x(sl, rel);
            /* One line is centered in the box, and Indic lines are taller than Latin ones. */
            float top = count == 1 ? (ed.boundingBox.height - sl->line_height) * 0.5f : pad_y - app->composer_scroll_y;
            cy = ed.boundingBox.y + top + (float)target_row * sl->line_height + 1.0f;
            ch = sl->line_height - 2.0f;
            free(lines);
        } else {
            const fly_shaped_line_t *sl = fly_text_shape(&app->te, text, text_len, FLY_FONT_UI, font_size);
            cx = ed.boundingBox.x + pad_x + fly_text_caret_x(sl, caret);
            cy = ed.boundingBox.y + (ed.boundingBox.height - (sl->line_height - 2.0f)) * 0.5f;
            ch = sl->line_height - 2.0f;
        }
    } else if (!multiline) {
        cy = ed.boundingBox.y + (ed.boundingBox.height - ch) * 0.5f;
    }

    if (multiline) {
        float min_y = ed.boundingBox.y + 4.0f;
        float max_y = ed.boundingBox.y + ed.boundingBox.height - 4.0f;
        if (cy + ch <= min_y || cy >= max_y) return;
        if (cy < min_y) { ch -= (min_y - cy); cy = min_y; }
        if (cy + ch > max_y) ch = max_y - cy;
        if (ch < 2.0f) return;
    }

    /* Snap caret to crisp physical Retina pixel column. */
    float inv = 1.0f / app->dpi;
    cx = floorf(cx * app->dpi + 0.5f) * inv;
    cy = floorf(cy * app->dpi + 0.5f) * inv;
    fly_gpu_push_box(&app->gpu, cx, cy, 2.0f, ch, 1.0f, 1.0f, 1.0f, 1.0f,
                     (fly_rgba_t){ 0.42f, 0.74f, 1.0f, 1.0f },
                     (fly_rgba_t){ 0, 0, 0, 0 }, 0, 0, 0, 0);
}

#define FLY_COPY_FLASH_MS         450u
#define FLY_COPY_FLASH_REDUCED_MS 250u

static void copy_flash_start(gui_app_t *app, copy_flash_kind_t kind, uint32_t id, size_t b0, size_t b1) {
    if (!app || kind == COPY_FLASH_NONE) return;
    bool reduced = (app->rt != nullptr) && fly_toml_get_bool(&app->rt->config, "reduced_motion", false);
    uint64_t dur = reduced ? FLY_COPY_FLASH_REDUCED_MS : FLY_COPY_FLASH_MS;
    app->copy_flash_kind = kind;
    app->copy_flash_id = id;
    app->copy_flash_b0 = b0;
    app->copy_flash_b1 = b1;
    app->copy_flash_dur_ms = dur;
    app->copy_flash_until_ms = fly_monotonic_ms() + dur;
}

static float copy_flash_strength(const gui_app_t *app, uint64_t now_ms) {
    if (!app || app->copy_flash_kind == COPY_FLASH_NONE || app->copy_flash_dur_ms == 0) return 0.0f;
    if (now_ms >= app->copy_flash_until_ms) return 0.0f;
    bool reduced = (app->rt != nullptr) && fly_toml_get_bool(&app->rt->config, "reduced_motion", false);
    if (reduced) return 0.55f;
    float rem = (float)(app->copy_flash_until_ms - now_ms) / (float)app->copy_flash_dur_ms;
    if (rem > 1.0f) rem = 1.0f;
    return rem * rem;
}

static void draw_byte_range_overlay(gui_app_t *app, uint32_t block_id, size_t s0, size_t s1,
                                    fly_rgba_t fill, fly_rgba_t border, float bw) {
    Clay_ElementData sed = Clay_GetElementData(CLAY_ID("Stream"));
    float sy_min = sed.found ? sed.boundingBox.y : 0.0f;
    float sy_max = sed.found ? (sed.boundingBox.y + sed.boundingBox.height) : (float)app->win_h;
    const fly_ui_block_t *blk = fly_blocks_find(&app->blocks, block_id);
    if (!blk || !blk->text || blk->len == 0) return;
    if (s0 > s1) { size_t tmp = s0; s0 = s1; s1 = tmp; }
    if (s1 > blk->len) s1 = blk->len;
    if (s0 >= s1) return;

    for (size_t i = 0; i < app->sel_line_count; i++) {
        const sel_line_rec_t *r = &app->sel_lines[i];
        if (r->block_id != block_id || r->h <= 0.0f) continue;
        if (r->line_end < s0 || r->line_start > s1) continue;
        if (r->line_end == s0 && r->line_start != r->line_end) continue;
        if (r->line_start == s1 && r->line_start != r->line_end) continue;

        float ly0 = r->y, ly1 = r->y + r->h;
        if (ly1 <= sy_min || ly0 >= sy_max) continue;
        if (ly0 < sy_min) ly0 = sy_min;
        if (ly1 > sy_max) ly1 = sy_max;

        size_t a = (s0 > r->line_start) ? (s0 - r->line_start) : 0;
        size_t b = (s1 < r->line_end) ? (s1 - r->line_start) : (r->line_end - r->line_start);
        size_t lln = r->line_end - r->line_start;
        if (a > lln) a = lln;
        if (b > lln) b = lln;

        float x0 = r->x, x1 = r->x + 6.0f;
        if (lln > 0) {
            const fly_shaped_line_t *sl = fly_text_shape(&app->te, blk->text + r->line_start, lln, r->font_id, r->font_size);
            x0 = r->x + fly_text_caret_x(sl, a);
            x1 = r->x + fly_text_caret_x(sl, b);
            if (x1 - x0 < 3.0f && s0 < r->line_start && s1 > r->line_end) x1 = x0 + 6.0f;
        }
        if (x1 > x0) {
            fly_gpu_push_box(&app->gpu, x0, ly0, x1 - x0, ly1 - ly0, 2.0f, 2.0f, 2.0f, 2.0f, fill, border, bw, bw, bw, bw);
        }
    }
}

static void draw_selection_overlay(gui_app_t *app) {
    for (size_t i = 0; i < app->sel_line_count; i++) {
        Clay_ElementData ed = Clay_GetElementData(CLAY_IDI("SelLn", (uint32_t)i));
        if (ed.found) {
            app->sel_lines[i].x = ed.boundingBox.x;
            app->sel_lines[i].y = ed.boundingBox.y;
            app->sel_lines[i].w = ed.boundingBox.width;
            app->sel_lines[i].h = ed.boundingBox.height;
        }
    }

    if (!app->sel_active || app->sel_start_byte == app->sel_end_byte) return;
    fly_rgba_t hl = { 0.28f, 0.58f, 0.98f, 0.30f };
    fly_rgba_t no = { 0, 0, 0, 0 };
    draw_byte_range_overlay(app, app->sel_block_id, app->sel_start_byte, app->sel_end_byte, hl, no, 0.0f);
}

static void draw_copy_flash_overlay(gui_app_t *app) {
    float k = copy_flash_strength(app, fly_monotonic_ms());
    if (k <= 0.0f) return;

    Clay_Color ac = app->th.accent;
    float ar = ac.r / 255.0f, ag = ac.g / 255.0f, ab = ac.b / 255.0f;
    fly_rgba_t fill = { ar, ag, ab, 0.24f * k };
    fly_rgba_t border = { ar, ag, ab, 0.72f * k };

    if (app->copy_flash_kind == COPY_FLASH_SEL) {
        draw_byte_range_overlay(app, app->copy_flash_id, app->copy_flash_b0, app->copy_flash_b1, fill, border, 1.0f);
        return;
    }

    Clay_BoundingBox bb = { 0 };
    bool have = false;
    bool clip_stream = false;
    float rad = 8.0f;

    if (app->copy_flash_kind == COPY_FLASH_BLOCK) {
        const fly_ui_block_t *blk = fly_blocks_find(&app->blocks, app->copy_flash_id);
        if (blk && blk->lay_drawn) {
            Clay_ElementData ed = Clay_GetElementData(CLAY_IDI("BlockCard", blk->id));
            if (ed.found) { bb = ed.boundingBox; have = true; clip_stream = true; }
        }
    } else if (app->copy_flash_kind == COPY_FLASH_FAV) {
        if (app->show_favorites && app->copy_flash_id < app->favorite_count) {
            Clay_ElementData ed = Clay_GetElementData(CLAY_IDI("FavCard", app->copy_flash_id));
            if (ed.found) { bb = ed.boundingBox; have = true; clip_stream = true; rad = 9.0f; }
        }
    } else if (app->copy_flash_kind == COPY_FLASH_DRAWER) {
        if (app->show_drawer) {
            Clay_ElementData ed = Clay_GetElementData(CLAY_ID("ArtifactDrawer"));
            if (ed.found) { bb = ed.boundingBox; have = true; rad = 0.0f; }
        }
    } else if (app->copy_flash_kind == COPY_FLASH_COMPOSER) {
        Clay_ElementData ed = Clay_GetElementData(CLAY_ID("ComposerBox"));
        if (ed.found) { bb = ed.boundingBox; have = true; rad = 9.0f; }
    }

    if (!have || bb.width <= 0.0f || bb.height <= 0.0f) return;
    float x0 = bb.x, y0 = bb.y, x1 = bb.x + bb.width, y1 = bb.y + bb.height;
    if (clip_stream) {
        Clay_ElementData sed = Clay_GetElementData(CLAY_ID("Stream"));
        if (sed.found) {
            float sx0 = sed.boundingBox.x, sy0 = sed.boundingBox.y;
            float sx1 = sx0 + sed.boundingBox.width, sy1 = sy0 + sed.boundingBox.height;
            if (x0 < sx0) x0 = sx0;
            if (x1 > sx1) x1 = sx1;
            if (y0 < sy0) y0 = sy0;
            if (y1 > sy1) y1 = sy1;
        }
    }
    if (x1 <= x0 || y1 <= y0) return;
    float bw = 1.5f;
    fly_gpu_push_box(&app->gpu, x0, y0, x1 - x0, y1 - y0, rad, rad, rad, rad, fill, border, bw, bw, bw, bw);
}

static void draw_links_overlay(gui_app_t *app) {
    if (app->show_favorites || app->sel_line_count == 0) return;
    Clay_ElementData sed = Clay_GetElementData(CLAY_ID("Stream"));
    float sy_min = sed.found ? sed.boundingBox.y : 0.0f;
    float sy_max = sed.found ? (sed.boundingBox.y + sed.boundingBox.height) : (float)app->win_h;
    fly_rgba_t ul_url  = { 0.36f, 0.72f, 1.00f, 0.85f };
    fly_rgba_t ul_path = { 0.44f, 0.86f, 0.66f, 0.78f };
    fly_rgba_t no = { 0, 0, 0, 0 };

    for (size_t i = 0; i < app->sel_line_count; i++) {
        const sel_line_rec_t *r = &app->sel_lines[i];
        if (r->h <= 0.0f || r->y + r->h <= sy_min || r->y >= sy_max) continue;
        const fly_ui_block_t *blk = fly_blocks_find(&app->blocks, r->block_id);
        if (!blk || !blk->text || r->line_end <= r->line_start) continue;
        size_t lln = r->line_end - r->line_start;
        fly_link_span_t links[16];
        size_t ln = fly_links_find(blk->text + r->line_start, lln, app->launch_cwd, links, 16);
        if (ln == 0) continue;

        const fly_shaped_line_t *sl = fly_text_shape(&app->te, blk->text + r->line_start, lln, r->font_id, r->font_size);
        float uy = r->y + r->h - 2.0f;
        if (uy < sy_min || uy > sy_max - 1.0f) continue;
        for (size_t k = 0; k < ln; k++) {
            float x0 = r->x + fly_text_caret_x(sl, links[k].start);
            float x1 = r->x + fly_text_caret_x(sl, links[k].end);
            if (x1 > x0 + 2.0f) {
                fly_gpu_push_box(&app->gpu, x0, uy, x1 - x0, 1.0f, 0, 0, 0, 0,
                                 links[k].is_url ? ul_url : ul_path, no, 0, 0, 0, 0);
            }
        }
    }
}

/* Returns true if the position changed, so the caller draws another frame. */
static bool scroll_to_bottom(Clay_ScrollContainerData sc) {
    float y = -fmaxf(0.0f, sc.contentDimensions.height - sc.scrollContainerDimensions.height);
    if (fabsf(sc.scrollPosition->y - y) < 0.5f) return false;
    sc.scrollPosition->y = y;
    return true;
}

static bool scrolled_to_bottom(Clay_ScrollContainerData sc) {
    return sc.contentDimensions.height + sc.scrollPosition->y <= sc.scrollContainerDimensions.height + 4.0f;
}

/* Only blocks near the viewport are laid out; the rest are one spacer above and one below.
 * Without this every key press costs time in proportion to the length of the session. */
#define STREAM_GAP 4.0f

static float block_h(const fly_ui_block_t *b) { return b->folded ? 0.0f : b->lay_h + STREAM_GAP; }

/* Finished tools in a row, and any thinking between them, show as one line until opened. */
static size_t tool_run(const gui_app_t *app, size_t at, uint32_t *n) {
    size_t last = at;
    *n = 0;
    for (size_t k = at; k < app->blocks.count && (k == at || k != app->stream_clear_at); k++) {
        const fly_ui_block_t *b = &app->blocks.items[k];
        if (b->kind == FLY_BLK_TOOL && !b->is_running) { last = k; ++*n; }
        else if (b->kind != FLY_BLK_THINKING) break;
    }
    return last;
}

static void tool_groups(gui_app_t *app) {
    fly_ui_block_t *it = app->blocks.items;
    for (size_t i = 0; i < app->blocks.count; i++) {
        it[i].folded = false;
        it[i].group_n = 0;
        if (it[i].kind != FLY_BLK_TOOL || it[i].is_running) continue;
        uint32_t n = 0;
        size_t last = tool_run(app, i, &n);
        if (n < 2) continue;
        /* Never hide an opened tool or the block being jumped to. */
        for (size_t k = i; k <= last; k++) {
            if ((it[k].kind == FLY_BLK_TOOL && !it[k].collapsed) || (app->scroll_to_block_id != 0 && it[k].id == app->scroll_to_block_id)) it[i].group_open = true;
        }
        it[i].group_n = n;
        for (size_t k = i + 1; k <= last; k++) {
            it[k].folded = !it[i].group_open;
            it[k].group_n = 0;
        }
        i = last;
    }
}

static void tool_group_toggle(gui_app_t *app, size_t at) {
    fly_ui_block_t *it = app->blocks.items;
    uint32_t n = 0;
    size_t last = tool_run(app, at, &n);
    it[at].group_open = !it[at].group_open;
    for (size_t k = at; !it[at].group_open && k <= last; k++) if (it[k].kind == FLY_BLK_TOOL) it[k].collapsed = true;
}

static void emit_group_row(gui_app_t *app, size_t at) {
    const fly_ui_block_t *it = app->blocks.items;
    uint32_t n = 0, bad = 0;
    uint64_t ms = 0;
    size_t last = tool_run(app, at, &n);
    for (size_t k = at; k <= last; k++) {
        if (it[k].kind != FLY_BLK_TOOL) continue;
        bad += it[k].is_error;
        ms += it[k].dur_ms;
    }
    char l[64], f[32];
    int w = snprintf(l, sizeof(l), "Ran %u tools", n);
    if (ms >= 60000u) snprintf(l + w, sizeof(l) - (size_t)w, " · %llum %llus", (unsigned long long)(ms / 60000u), (unsigned long long)(ms / 1000u % 60u));
    else if (ms > 0) snprintf(l + w, sizeof(l) - (size_t)w, " · %.1fs", (double)ms / 1000.0);
    CLAY({
        .id = CLAY_IDI("GroupHdr", it[at].id),
        .layout = { .layoutDirection = CLAY_LEFT_TO_RIGHT, .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(26) }, .childGap = 6, .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } },
    }) {
        emit_ui_icon(app, it[at].group_open ? FLY_ICON_CHEVRON_DOWN : FLY_ICON_CHEVRON_RIGHT, 13.0f, app->th.text_dim);
        CLAY_TEXT(str_arena_cstr(&app->sarena, l), CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI, .fontSize = 13, .textColor = app->th.text_dim }));
        if (bad > 0) {
            snprintf(f, sizeof(f), "%u failed", bad);
            CLAY_TEXT(str_arena_cstr(&app->sarena, f), CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI, .fontSize = 13, .textColor = app->th.red }));
        }
    }
}

static float block_height_estimate(const fly_ui_block_t *b, float w) {
    if (b->collapsed) return 38.0f;
    if (b->img_h > 0.0f) return b->img_h + 40.0f;
    if (b->viz_data) return 260.0f;
    if (b->kind == FLY_BLK_PROSE && w > FLY_PROSE_W) w = FLY_PROSE_W;
    float lines = (float)b->len * 7.5f / w + 1.0f;
    for (const char *p = b->text; p && (p = strchr(p, '\n')); p++) lines += 1.0f;
    return lines * 20.0f + 34.0f;
}

static float stream_clear_pad(const gui_app_t *app, float view_h) {
    if (app->stream_clear_at == 0 || app->stream_clear_at > app->blocks.count) return 0.0f;
    float after = 0.0f;
    for (size_t i = app->stream_clear_at; i < app->blocks.count; i++) after += block_h(&app->blocks.items[i]);
    return fmaxf(0.0f, view_h - after);
}

/* Range of the stream, in content coordinates, that build_ui must lay out. */
static void stream_window(gui_app_t *app, float w, float view_h, float *top, float *bot) {
    float total = 0.0f, target = -1.0f;
    tool_groups(app);
    for (size_t i = 0; i < app->blocks.count; i++) {
        fly_ui_block_t *b = &app->blocks.items[i];
        if (b->lay_h <= 0.0f) b->lay_h = block_height_estimate(b, w);
        if (app->scroll_to_block_id != 0 && b->id == app->scroll_to_block_id) target = total;
        total += block_h(b);
    }
    total += stream_clear_pad(app, view_h);
    Clay_ScrollContainerData sc = Clay_GetScrollContainerData(CLAY_ID("Stream"));
    float y = (sc.found && sc.scrollPosition) ? -sc.scrollPosition->y : 0.0f;
    if (target >= 0.0f) y = target;
    else if (app->auto_scroll) y = fmaxf(0.0f, total - view_h);
    *top = y - view_h * 0.5f;
    *bot = y + view_h * 1.5f;
}

static void emit_stream_gap(float h) {
    if (h > 0.0f) CLAY({ .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(h - STREAM_GAP) } } }) {}
}

/* Store real heights. A block above the viewport that differs from its estimate must not move what is being read. */
static bool stream_measure(gui_app_t *app) {
    Clay_ScrollContainerData sc = Clay_GetScrollContainerData(CLAY_ID("Stream"));
    if (app->grid_2x2 || app->show_favorites || !sc.found || !sc.scrollPosition) return false;
    float y = 0.0f, shift = 0.0f, view_top = -sc.scrollPosition->y;
    bool changed = false;
    for (size_t i = 0; i < app->blocks.count; i++) {
        fly_ui_block_t *b = &app->blocks.items[i];
        float old = b->lay_h;
        if (b->folded) continue;
        if (b->lay_drawn) {
            Clay_ElementData ed = Clay_GetElementData(CLAY_IDI("BlockCard", b->id));
            if (ed.found && fabsf(ed.boundingBox.height - old) > 0.5f) {
                b->lay_h = ed.boundingBox.height;
                changed = true;
                if (y + old <= view_top) shift += b->lay_h - old;
            }
        }
        y += old + STREAM_GAP;
    }
    if (shift != 0.0f && !app->auto_scroll) sc.scrollPosition->y -= shift;
    return changed;
}

static bool update_scroll_follow(gui_app_t *app) {
    bool moved = false;
    Clay_ScrollContainerData sc = Clay_GetScrollContainerData(CLAY_ID("Stream"));
    if (!app->grid_2x2 && !app->show_favorites && sc.found && sc.scrollPosition) {
        float w = sc.scrollContainerDimensions.width, h = sc.scrollContainerDimensions.height;
        /* Resizing the pane or the composer moves the bottom away; stay with it. */
        if (app->stream_follow && (w != app->stream_view_w || h != app->stream_view_h)) app->auto_scroll = true;
        app->stream_view_w = w;
        app->stream_view_h = h;
        if (app->auto_scroll) moved = scroll_to_bottom(sc);
        app->stream_follow = scrolled_to_bottom(sc);
    }
    app->auto_scroll = false;
    sc = Clay_GetScrollContainerData(CLAY_ID("OutlineList"));
    if (app->show_sidebar && sc.found && sc.scrollPosition) {
        /* New rows keep the newest in view, unless you scrolled up to read. */
        if (app->outline_len != app->outline_seen && (app->outline_seen == 0 || app->outline_follow)) moved |= scroll_to_bottom(sc);
        app->outline_seen = app->outline_len;
        app->outline_follow = scrolled_to_bottom(sc);
    }
    for (int s = 0; app->grid_2x2 && s < 4; s++) {
        sc = Clay_GetScrollContainerData(CLAY_IDI("PaneBody", (uint32_t)s));
        if (!sc.found || !sc.scrollPosition) continue;
        if (app->pane_follow[s]) moved |= scroll_to_bottom(sc);
        app->pane_follow[s] = scrolled_to_bottom(sc);
    }
    return moved;
}

static fly_rgba_t rgba_of(Clay_Color c, float a) {
    return (fly_rgba_t){ c.r / 255.0f, c.g / 255.0f, c.b / 255.0f, a };
}

#define PANE_GAP 4.0f /* between panes, and around them */
#define SIDEBAR_W 268.0f
#define DRAWER_W  420.0f

/* Line of a draggable divider: 0 sidebar, 1 drawer, 2 split columns, 3 split rows. False if not on screen. */
static bool split_line(const gui_app_t *app, int idx, Clay_BoundingBox *out) {
    if (idx == 0 || idx == 1) {
        if (idx == 0 ? !app->show_sidebar : (!app->show_drawer || app->drawer_max)) return false;
        Clay_ElementData d = Clay_GetElementData(idx == 0 ? CLAY_ID("Sidebar") : CLAY_ID("ArtifactDrawer"));
        *out = d.boundingBox;
        if (idx == 0) out->x += out->width;
        out->width = 0.0f;
        return d.found;
    }
    if (!app->grid_2x2 || app->show_favorites || (app->show_drawer && app->drawer_max)) return false;
    Clay_ElementData a = Clay_GetElementData(CLAY_IDI("GridPane", 0)), z = Clay_GetElementData(CLAY_IDI("GridPane", 3));
    if (!a.found || !z.found) return false;
    Clay_BoundingBox p = a.boundingBox, q = z.boundingBox;
    if (idx == 2) *out = (Clay_BoundingBox){ p.x + p.width + PANE_GAP * 0.5f, p.y, 0.0f, q.y + q.height - p.y };
    else          *out = (Clay_BoundingBox){ p.x, p.y + p.height + PANE_GAP * 0.5f, q.x + q.width - p.x, 0.0f };
    return true;
}

static int split_at(const gui_app_t *app, float mx, float my) {
    for (int i = 0; i < 4; i++) {
        Clay_BoundingBox b;
        if (!split_line(app, i, &b)) continue;
        float px = i == 3 ? 0.0f : 5.0f, py = i == 3 ? 5.0f : 0.0f;
        if (mx >= b.x - px && mx <= b.x + b.width + px && my >= b.y - py && my <= b.y + b.height + py) return i;
    }
    return -1;
}

static float clampf(float v, float lo, float hi) {
    return fmaxf(lo, fminf(v, hi));
}

static void split_drag(gui_app_t *app, float mx, float my) {
    float win = (float)app->win_w;
    Clay_BoundingBox col, row;
    if (app->drag_split_idx == 0) {
        app->sidebar_w = clampf(mx, 180.0f, fminf(480.0f, win - (app->show_drawer ? app->drawer_w : 0.0f) - 320.0f));
    } else if (app->drag_split_idx == 1) {
        app->drawer_w = clampf(win - mx, 260.0f, fminf(720.0f, win - (app->show_sidebar ? app->sidebar_w : 0.0f) - 320.0f));
    } else if (split_line(app, 2, &col) && split_line(app, 3, &row)) {
        if (app->drag_split_idx == 2) app->split_x = clampf((mx - row.x) / fmaxf(1.0f, row.width), 0.2f, 0.8f);
        else                          app->split_y = clampf((my - col.y) / fmaxf(1.0f, col.height), 0.2f, 0.8f);
    }
}

static void pane_sizes_save(const gui_app_t *app) {
    char path[1080];
    if (!get_reload_file_path("pane_sizes.toml", path, sizeof(path))) return;
    FILE *fp = fopen(path, "wb");
    if (!fp) return;
    fprintf(fp, "sidebar = %d\ndrawer = %d\nsplit_x = %d\nsplit_y = %d\n", (int)app->sidebar_w, (int)app->drawer_w,
            (int)lroundf(app->split_x * 1000.0f), (int)lroundf(app->split_y * 1000.0f));
    (void)fclose(fp);
}

static void pane_sizes_load(gui_app_t *app) {
    char path[1080], err[128];
    fly_toml_doc_t doc = { 0 };
    if (get_reload_file_path("pane_sizes.toml", path, sizeof(path))) (void)fly_toml_parse_file(&doc, path, err, sizeof(err));
    app->sidebar_w = clampf((float)fly_toml_get_int(&doc, "sidebar", (int64_t)SIDEBAR_W), 180.0f, 480.0f);
    app->drawer_w  = clampf((float)fly_toml_get_int(&doc, "drawer", (int64_t)DRAWER_W), 260.0f, 720.0f);
    app->split_x   = clampf((float)fly_toml_get_int(&doc, "split_x", 500) / 1000.0f, 0.2f, 0.8f);
    app->split_y   = clampf((float)fly_toml_get_int(&doc, "split_y", 500) / 1000.0f, 0.2f, 0.8f);
    fly_toml_destroy(&doc);
}

/* Small handle in the middle of a divider, so it is clear the divider can be dragged. */
static void emit_split_grip(const gui_app_t *app, Clay_ElementId parent, Clay_FloatingAttachPointType at, Clay_Vector2 offset, bool row) {
    CLAY({
        .layout = { .sizing = { CLAY_SIZING_FIXED(row ? 32 : 3), CLAY_SIZING_FIXED(row ? 3 : 32) } },
        .backgroundColor = app->th.text_dim,
        .cornerRadius = CLAY_CORNER_RADIUS(1.5f),
        .floating = {
            .attachTo = CLAY_ATTACH_TO_ELEMENT_WITH_ID,
            .parentId = parent.id,
            .attachPoints = { .element = CLAY_ATTACH_POINT_CENTER_CENTER, .parent = at },
            .offset = offset,
            .zIndex = 1,
            .pointerCaptureMode = CLAY_POINTER_CAPTURE_MODE_PASSTHROUGH,
        },
    }) {}
}

static bool scrollbar_covered_by_overlay(const gui_app_t *app, float x, float y, float h) {
    struct { bool open; Clay_ElementId id; } ov[] = {
        { app->show_sess_ctx, CLAY_ID("SessionCtxMenu") },
        { app->show_ctx_menu, CLAY_ID("ContextMenu") },
        { app->show_more,     CLAY_ID("MoreMenu") },
        { app->show_palette,  CLAY_ID("PaletteOverlay") },
        { app->show_models,   CLAY_ID("ModelsOverlay") },
        { app->show_export,   CLAY_ID("ExportOverlay") },
        { app->show_rename,   CLAY_ID("RenameOverlay") },
        { app->show_approval, CLAY_ID("ApprovalOverlay") },
        { app->show_confirm,  CLAY_ID("ConfirmOverlay") },
    };
    for (size_t k = 0; k < sizeof(ov) / sizeof(ov[0]); k++) {
        if (!ov[k].open) continue;
        Clay_ElementData od = Clay_GetElementData(ov[k].id);
        if (!od.found) continue;
        float ox0 = od.boundingBox.x, oy0 = od.boundingBox.y;
        float ox1 = ox0 + od.boundingBox.width, oy1 = oy0 + od.boundingBox.height;
        if (x + 6.0f > ox0 && x < ox1 && y + h > oy0 && y < oy1) return true;
    }
    return false;
}

static void draw_scrollbars_overlay(gui_app_t *app) {
    /* Subtle accent highlight on hovered or dragged pane splitters. */
    int hot = app->drag_split_idx >= 0 ? app->drag_split_idx : app->hover_split_idx;
    Clay_BoundingBox hb;
    if (hot >= 0 && split_line(app, hot, &hb)) {
        fly_rgba_t sc = rgba_of(app->th.accent, app->drag_split_idx >= 0 ? 0.90f : 0.45f);
        if (hot == 3) fly_gpu_push_box(&app->gpu, hb.x, hb.y - 1.5f, hb.width, 3.0f, 0, 0, 0, 0, sc, sc, 0, 0, 0, 0);
        else          fly_gpu_push_box(&app->gpu, hb.x - 1.5f, hb.y, 3.0f, hb.height, 0, 0, 0, 0, sc, sc, 0, 0, 0, 0);
    }
    Clay_ElementId ids[3] = {
        CLAY_ID("Stream"),
        app->sidebar_tab == 2 ? CLAY_ID("SessionsList")
            : (app->sidebar_tab == 1 ? CLAY_ID("ControlList") : CLAY_ID("OutlineList")),
        CLAY_ID("ArtifactDrawer"),
    };
    for (int i = 0; i < 3; i++) {
        scrollbar_info_t *sb = &app->scrollbars[i];
        sb->id = ids[i];
        sb->visible = false;
        if (i == 1 && !app->show_sidebar) continue;
        Clay_ScrollContainerData sc = Clay_GetScrollContainerData(ids[i]);
        Clay_ElementData ed = Clay_GetElementData(ids[i]);
        if (!sc.found || !ed.found || !sc.scrollPosition) continue;
        float view_h = sc.scrollContainerDimensions.height;
        float cont_h = sc.contentDimensions.height;
        if (cont_h <= view_h + 1.0f || view_h < 40.0f) continue;

        float max_s = cont_h - view_h;
        float track_h = view_h - 8.0f;
        float track_y = ed.boundingBox.y + 4.0f;
        float track_x = ed.boundingBox.x + ed.boundingBox.width - 8.0f;
        if (i == 0) {
            Clay_ElementData mp = Clay_GetElementData(CLAY_ID("MainPane"));
            if (mp.found && track_x > mp.boundingBox.x + mp.boundingBox.width - 8.0f) {
                track_x = mp.boundingBox.x + mp.boundingBox.width - 8.0f;
            }
        }
        float thumb_h = fmaxf(28.0f, track_h * (view_h / cont_h));
        float prog = -sc.scrollPosition->y / max_s;
        if (prog < 0.0f) prog = 0.0f;
        if (prog > 1.0f) prog = 1.0f;
        float thumb_y = track_y + prog * (track_h - thumb_h);

        if (scrollbar_covered_by_overlay(app, track_x, track_y, track_h)) continue;

        sb->visible = true;
        sb->track_x = track_x;
        sb->track_y = track_y;
        sb->track_h = track_h;
        sb->thumb_y = thumb_y;
        sb->thumb_h = thumb_h;
        sb->max_scroll = max_s;

        bool hot = (app->drag_scroll_idx == i) ||
                   (g_mouse_x >= track_x - 4.0f && g_mouse_x <= track_x + 10.0f &&
                    g_mouse_y >= track_y && g_mouse_y <= track_y + track_h);
        fly_rgba_t track_c = rgba_of(app->th.text_dim, hot ? 0.20f : 0.08f);
        fly_rgba_t thumb_c = app->drag_scroll_idx == i ? rgba_of(app->th.accent, 0.92f) : rgba_of(app->th.text_dim, hot ? 0.80f : 0.50f);
        fly_rgba_t no = { 0, 0, 0, 0 };
        fly_gpu_push_box(&app->gpu, track_x, track_y, 6.0f, track_h, 3, 3, 3, 3, track_c, no, 0, 0, 0, 0);
        fly_gpu_push_box(&app->gpu, track_x, thumb_y, 6.0f, thumb_h, 3, 3, 3, 3, thumb_c, no, 0, 0, 0, 0);
    }
}

static void insert_utf8_at_caret(char *buf, size_t *len, size_t *caret, size_t cap, const char *add);

static void handle_drop_file(gui_app_t *app, const char *path) {
    if (!path || !path[0]) return;
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;

    if (fly_img_is_raster_path(path)) {
        uint8_t *rgba = nullptr, *raw = nullptr;
        uint32_t w = 0, h = 0;
        size_t raw_len = 0;
        float lw = 0.0f, lh = 0.0f;
        if (fly_img_load_file(path, 520, 420, &rgba, &w, &h, &lw, &lh, &raw, &raw_len)) {
            char sha[65] = { 0 };
            const char *mime = "image/png";
            if (strstr(base, ".jpg") || strstr(base, ".jpeg") || strstr(base, ".JPG") || strstr(base, ".JPEG")) mime = "image/jpeg";
            else if (strstr(base, ".bmp") || strstr(base, ".BMP")) mime = "image/bmp";
            else if (strstr(base, ".gif") || strstr(base, ".GIF")) mime = "image/gif";
            if (app->rt && app->rt->store && raw && raw_len > 0) {
                (void)fly_store_blob_put(app->rt->store, mime, raw, raw_len, sha);
            }
            if (raw && raw_len > 0) {
                queue_pending_image(app, base, mime, raw, raw_len);
            }
            free(raw);
            SDL_GPUTexture *tex = fly_gpu_create_image_rgba(&app->gpu, rgba, w, h);
            free(rgba);
            if (tex) {
                fly_ui_block_t *ib = fly_blocks_push_viz(&app->blocks, FLY_BLK_IMAGE, base, tex, nullptr);
                if (ib) {
                    ib->img_w = lw;
                    ib->img_h = lh;
                    snprintf(ib->file_path, sizeof(ib->file_path), "%s", path);
                    if (sha[0]) snprintf(ib->meta, sizeof(ib->meta), "%ux%u • %.12s", w, h, sha);
                    else snprintf(ib->meta, sizeof(ib->meta), "%ux%u", w, h);
                }
                app->auto_scroll = true;
                snprintf(app->status_msg, sizeof(app->status_msg), "Attached %s", base);
                return;
            }
        }
        snprintf(app->status_msg, sizeof(app->status_msg), "Image decode failed: %s", base);
        return;
    }

    if (fly_img_is_svg_path(path)) {
        FILE *fp = fopen(path, "rb");
        if (fp) {
            fseek(fp, 0, SEEK_END);
            long fsz = ftell(fp);
            fseek(fp, 0, SEEK_SET);
            if (fsz > 0 && fsz < 4L * 1024L * 1024L) {
                char *buf = (char *)malloc((size_t)fsz + 1);
                if (buf) {
                    size_t got = fread(buf, 1, (size_t)fsz, fp);
                    buf[got] = '\0';
                    fly_ui_block_t *sb = fly_blocks_push(&app->blocks, FLY_BLK_SVG, base, buf, false);
                    if (sb) {
                        snprintf(sb->file_path, sizeof(sb->file_path), "%s", path);
                        snprintf(sb->meta, sizeof(sb->meta), "%zu bytes", got);
                    }
                    free(buf);
                    fclose(fp);
                    app->auto_scroll = true;
                    snprintf(app->status_msg, sizeof(app->status_msg), "Attached SVG %s", base);
                    return;
                }
            }
            fclose(fp);
        }
        snprintf(app->status_msg, sizeof(app->status_msg), "SVG load failed: %s", base);
        return;
    }

    /* Check Office / ZIP archive (.docx, .xlsx, .pptx, .zip) via miniz */
    if (fly_zip_is_office_or_zip_path(path)) {
        char *extracted = nullptr;
        size_t elen = 0;
        if (fly_zip_extract_text(path, 16384u, &extracted, &elen) && extracted && elen > 0) {
            fly_ui_block_t *pb = fly_blocks_push(&app->blocks, FLY_BLK_PROSE, base, extracted, false);
            if (pb) {
                snprintf(pb->file_path, sizeof(pb->file_path), "%s", path);
                snprintf(pb->meta, sizeof(pb->meta), "extracted %zu B", elen);
                pb->collapsed = (elen > 1200u);
            }
            /* Also insert directly into ComposerBox if it fits comfortably. */
            if (elen + app->input_len + 64 < sizeof(app->input_buf)) {
                app->focus = FOCUS_COMPOSER;
                if (app->input_len > 0 && app->input_buf[app->input_len - 1] != '\n') {
                    insert_utf8_at_caret(app->input_buf, &app->input_len, &app->input_caret, sizeof(app->input_buf), "\n");
                }
                insert_utf8_at_caret(app->input_buf, &app->input_len, &app->input_caret, sizeof(app->input_buf), extracted);
                snprintf(app->status_msg, sizeof(app->status_msg), "Extracted %s (%zu B)", base, elen);
            } else {
                snprintf(app->status_msg, sizeof(app->status_msg), "Attached %s preview (%zu B)", base, elen);
            }
            free(extracted);
            app->auto_scroll = true;
            return;
        }
        free(extracted);
        snprintf(app->status_msg, sizeof(app->status_msg), "Could not extract: %s", base);
        return;
    }

    /* Non-image file: attach path directly at caret in ComposerBox. */
    app->focus = FOCUS_COMPOSER;
    if (app->input_len > 0 && app->input_caret > 0 && app->input_buf[app->input_caret - 1] != ' ' && app->input_buf[app->input_caret - 1] != '\n') {
        insert_utf8_at_caret(app->input_buf, &app->input_len, &app->input_caret, sizeof(app->input_buf), " ");
    }
    insert_utf8_at_caret(app->input_buf, &app->input_len, &app->input_caret, sizeof(app->input_buf), path);
    insert_utf8_at_caret(app->input_buf, &app->input_len, &app->input_caret, sizeof(app->input_buf), " ");
    snprintf(app->status_msg, sizeof(app->status_msg), "Inserted path: %s", base);
}


static bool str_contains_ci(const char *hay, const char *needle) {
    if (!needle || !needle[0]) return true;
    if (!hay || !hay[0]) return false;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i]) {
            char a = p[i], b = needle[i];
            if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
            if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
            if (a != b) break;
            i++;
        }
        if (i == nlen) return true;
    }
    return false;
}

bool slash_menu_active(const gui_app_t *app) {
    if (app->focus != FOCUS_COMPOSER || app->show_export || app->show_palette || app->slash_dismissed) return false;
    if (app->focus != FOCUS_COMPOSER) return false;
    if (app->input_len == 0 || app->input_buf[0] != '/') return false;
    if (memchr(app->input_buf, '\n', app->input_len) != nullptr) return false;
    return true;
}

int collect_slash_items(const fly_runtime_t *rt, const char *query, slash_item_t *out, int max_items) {
    static const slash_item_t k_slash[] = {
        { "/help",            "/help",                          "Show commands & keyboard shortcuts",         "builtin", false },
        { "/tour",            "/tour [reset]",                  "Interactive feature tour in side drawer",    "builtin", false },
        { "/extend-demo",     "/extend-demo",                   "Walkthrough: add C module + fly rebuild",    "ext",     false },
        { "/docs",            "/docs [search <q> | name]",      "Browse/search embedded docs offline",        "builtin", false },
        { "/config",          "/config",                        "Open Settings & API key modal",              "builtin", false },
        { "/new",             "/new",                           "Start a new SQLite session",                 "session", false },
        { "/cwd",             "/cwd [folder]",                  "Switch workspace folder & load AGENTS.md",   "session", false },
        { "/fork",            "/fork",                          "Fork current session into a new branch",     "session", false },
        { "/compact",         "/compact [focus notes]",         "Compact older context into a summary",       "session", false },
        { "/stats",           "/stats [reset]",                 "Show token, context & cost stats (or reset savings)", "session", false },
        { "/ctx",             "/ctx",                           "Open visual context breakdown inspector",    "session", false },
        { "/app",             "/app [inline] [name [args]]",    "Open live native FLY_MOD_UI mini-app drawer", "ext",   false },
        { "/apps",            "/apps",                          "List installed live native mini-apps",       "ext",     false },
        { "/map",             "/map [subdir]",                  "Generate tree-sitter repo symbol outline",   "code",    false },
        { "/rewind",          "/rewind [apply]",                "Preview or restore shadow-git checkpoint",   "git",     false },
        { "/worktree",        "/worktree [on|off|diff|clean]",  "Isolate 2x2 panes in git worktrees",         "git",     false },
        { "/stop",            "/stop",                          "Stop every running agent, including panes",  "session", false },
        { "/mode",            "/mode [auto|ask|readonly]",      "Set tool permission / approval mode",        "builtin", false },
        { "/short-output",    "/short-output [on|off]",         "Shorten command output for the model",       "builtin", false },
        { "/title",           "/title [custom name]",           "Summarize or rename current session title",  "session", false },
        { "/theme",           "/theme [system|dark|light]",     "Switch OS-synced, dark, or light theme",     "ui",      false },
        { "/vibe",            "/vibe [crisp|warm]",             "Switch Crisp (Linear) vs Warm (Editorial)",  "ui",      false },
        { "/syntax",          "/syntax [theme]",                "Select high-contrast syntax highlight theme","ui",      false },
        { "/clear",           "/clear",                         "Clear visible stream blocks",                "session", false },
        { "/favorites",       "/favorites",                     "Browse starred responses (newest first)",    "session", false },
        { "/export markdown", "/export markdown [path]",        "Export as Markdown (.md, dir + rename)",    "export",  false },
        { "/export html",     "/export html [path]",            "Export as HTML (.html, dir + rename)",      "export",  false },
        { "/export json",     "/export json [path]",            "Export as JSON (.json, dir + rename)",      "export",  false },
        { "/export docx",     "/export docx [path]",            "Export as Word (.docx, dir + rename)",      "export",  false },
        { "/export",          "/export [md|html|json|docx]",    "Open Export dialog (dir + rename)",          "export",  false },
        { "/model",           "/model <provider> <model>",      "Switch active provider and model",           "model",   true  },
        { "/providers",       "/providers",                     "List all saved provider profiles",           "model",   false },
        { "/provider",        "/provider <name>",               "Switch to a saved provider profile",         "model",   true  },
        { "/models",          "/models",                        "Fetch live /v1/models list from provider",   "model",   false },
        { "/skills",          "/skills",                        "List multi-harness SKILL.md skills",         "ext",     false },
        { "/plan",            "/plan [clear]",                  "View or clear session task checklist",       "plan",    false },
        { "/memory",          "/memory [search|set|del]",       "Cross-session SQLite FTS5 memory store",     "memory",  false },
        { "/lsp",             "/lsp",                           "Show connected LSP servers & status",        "code",    false },
        { "/guardrails",      "/guardrails",                    "Show active bash/path/secret guardrails",    "safety",  false },
        { "/allow",           "/allow [remove <id>|clear]",     "Commands that may run without asking",       "safety",  false },
        { "/templates",       "/templates [save <name> <text>|del <name>]", "Saved prompt templates (/t <name>)", "chat",    false },
        { "/logs",            "/logs",                          "Open live slide-out Debug Logs drawer",      "debug",   false },
        { "/reload",          "/reload",                        "Rebuild, self-test & hot-restart fly",       "dev",     false },
        { "/hot",             "/hot [ext/mod.c]",               "Flicker-free .dylib module hot reload",      "dev",     false },
        { "/changes",        "/changes",                       "Git staging, hunks & commit panel",          "git",     false },
        { "/tree",           "/tree",                          "Visual DAG of session branches & forks",     "session", false },
        { "/sessions",       "/sessions [bar]",                "Switch sessions via Cmd+K (or toggle bar)",  "session", false },
        { "/workspace",      "/workspace [add|list|open|edit|attach|detach|delete]", "Manage workspaces & shared defaults", "session", false },
        { "/find",           "/find",                          "Find text inside active session (Cmd+Shift+F)", "session", false },
        { "/history",        "/history [import|test|clear]",   "Search, import or erase input history",        "session", false },
        { "/queue",          "/queue <prompt>",                "Queue follow-up turn while streaming",       "chat",    true  },
        { "/mcp",            "/mcp [resources|prompts|reload]","MCP servers, resources, prompts & reload",   "ext",     false },
        { "/trust",           "/trust [allow|deny]",            "View/set project trust in SQLite",           "safety",  false },
        { "/xray",            "/xray [full|meta|clear]",        "Inspect turn decisions, wire & perf trace",  "dev",     false },
        { "/trace",           "/trace [all|export [path]]",     "Summarize persisted turn traces or write JSONL", "dev",  false },
        { "/remote",          "/remote",                        "Open Settings → Remote SSH servers",         "session", false },
        { "/delete-session",  "/delete-session",                "Delete current session from SQLite",         "session", false },
        { "/split",           "/split",                         "Toggle 2x2 split-session workspace",         "ui",      false },
        { "/thinking",        "/thinking <level>",              "Set thinking (off|low|medium|high|max)",     "model",   true  },
        { "/widget",          "/widget",                        "Insert interactive fly-ui widget card",      "viz",     false },
        { "/chart",           "/chart",                         "Insert persisted native fly-chart demo",     "viz",     false },
        { "/viz",             "/viz",                           "Insert full chart, DAG & table suite",       "viz",     false },
        { "/charts",          "/charts",                        "Insert line, bar, scatter & flamegraph",     "viz",     false },
        { "/graph",           "/graph",                         "Insert interactive pan/zoom DAG",            "viz",     false },
        { "/table",           "/table",                         "Insert sortable benchmark table",            "viz",     false },
        { "/svg",             "/svg",                           "Render inline sample SVG (NanoSVG)",         "media",   false },
        { "/image",           "/image",                         "Render SQLite blob via image_quad",          "media",   false },
        { "/md",              "/md",                            "Insert rich Markdown showcase",              "demo",    false },
        { "/indic",           "/indic",                         "Insert 9-script Indic shaping showcase",     "demo",    false },
        { "/diff",            "/diff",                          "Insert sample interactive diff card",        "demo",    false },
    };
    if (!query || query[0] != '/') return 0;
    const char *q = query;
    /* Trim trailing spaces for matching unless user typed just "/export " etc. */
    char qbuf[128];
    size_t ql = strlen(q);
    if (ql >= sizeof(qbuf)) ql = sizeof(qbuf) - 1;
    memcpy(qbuf, q, ql);
    qbuf[ql] = '\0';
    while (ql > 1 && qbuf[ql - 1] == ' ') qbuf[--ql] = '\0';

    int n = 0;
    for (size_t i = 0; i < sizeof(k_slash) / sizeof(k_slash[0]) && n < max_items; i++) {
        bool match = (qbuf[1] == '\0') ||
                     str_contains_ci(k_slash[i].cmd, qbuf) ||
                     str_contains_ci(k_slash[i].usage, qbuf) ||
                     str_contains_ci(k_slash[i].desc, qbuf + 1);
        if (match) out[n++] = k_slash[i];
    }
    if (rt && rt->ext_state) {
        size_t ec = fly_host_command_count(rt->ext_state);
        for (size_t i = 0; i < ec && n < max_items; i++) {
            const fly_command_def_t *cd = fly_host_command_at(rt->ext_state, i);
            if (!cd || !cd->name) continue;
            slash_item_t it = {};
            snprintf(it.cmd, sizeof(it.cmd), "/%s", cd->name);
            snprintf(it.usage, sizeof(it.usage), "/%s", cd->name);
            snprintf(it.desc, sizeof(it.desc), "%s", cd->description ? cd->description : "Extension command");
            snprintf(it.badge, sizeof(it.badge), "ext");
            it.needs_args = false;
            if (qbuf[1] == '\0' || str_contains_ci(it.cmd, qbuf) || str_contains_ci(it.desc, qbuf + 1)) {
                out[n++] = it;
            }
        }
    }
    return n;
}

static void apply_slash_item(gui_app_t *app, const slash_item_t *it, bool execute) {
    if (!it) return;
    if (!execute || (it->needs_args && strcmp(app->input_buf, it->cmd) != 0 && strncmp(app->input_buf, it->cmd, strlen(it->cmd)) != 0)) {
        snprintf(app->input_buf, sizeof(app->input_buf), "%s%s", it->cmd, it->needs_args ? " " : "");
        app->input_len = strlen(app->input_buf);
        app->input_caret = app->input_len;
        app->slash_sel = 0;
        app->slash_dismissed = false;
        return;
    }
    char cmd_copy[128];
    snprintf(cmd_copy, sizeof(cmd_copy), "%s", it->cmd);
    app->input_buf[0] = '\0';
    app->input_len = 0;
    app->input_caret = 0;
    app->slash_sel = 0;
    app->slash_dismissed = false;
    input_sel_clear(app);
    submit_prompt(app, cmd_copy);
}

/* How well `query` matches `text`, or -1. Letters must appear in order; runs and word starts score higher. */
int palette_score(const char *text, const char *query) {
    if (!query[0]) return 0;
    if (str_contains_ci(text, query)) {
        size_t ql = strlen(query);
        for (const char *p = text; *p; p++) {
            if ((p == text || !isalnum((unsigned char)p[-1])) && strncasecmp(p, query, ql) == 0) {
                return (p == text ? 260 : 220) - (int)(strlen(text) / 8);
            }
        }
        return 150 - (int)(strlen(text) / 8);
    }
    int score = 0, run = 0;
    const char *q = query;
    for (const char *p = text; *p && *q; p++) {
        if (*q == ' ') { q++; run = 0; p--; continue; }
        if (tolower((unsigned char)*p) == tolower((unsigned char)*q)) {
            score += 1 + run * 3 + ((p == text || !isalnum((unsigned char)p[-1])) ? 8 : 0);
            run++;
            q++;
        } else {
            run = 0;
        }
    }
    if (*q) return -1;
    /* Scattered letters are noise: ask for some structure per letter typed. */
    return score >= (int)strlen(query) * 3 ? score : -1;
}

/* `bias` orders the unfiltered list and breaks ties; equal scores keep insertion order. */
static int palette_add(palette_item_t *out, int *scores, int n, int max, const palette_item_t *it, const char *q, int bias) {
    int s = palette_score(it->label, q), c = palette_score(it->cmd[0] == '@' ? "" : it->cmd + 1, q);
    if (it->cmd[0] == '@' && q[0]) c = -1;
    if (c > s) s = c;
    if (s < 0) return n;
    s = s * 4 + bias;
    int at = n;
    while (at > 0 && scores[at - 1] < s) at--;
    if (at >= max) return n;
    int tail = (n < max ? n : max - 1) - at;
    memmove(&out[at + 1], &out[at], (size_t)tail * sizeof(*out));
    memmove(&scores[at + 1], &scores[at], (size_t)tail * sizeof(*scores));
    out[at] = *it;
    scores[at] = s;
    return n < max ? n + 1 : max;
}

/* Every word of the query is in the text, give or take a typing slip in longer words. */
static bool typo_match(const char *text, const char *query) {
    static const char seps[] = " \t\n/=:,;|&\"'()";
    for (const char *q = query + strspn(query, seps); *q; q += strspn(q, seps)) {
        size_t ql = strcspn(q, seps);
        int allow = ql >= 8 ? 2 : ql >= 4 ? 1 : 0;
        bool hit = false;
        for (const char *t = text + strspn(text, seps); *t && !hit; t += strspn(t, seps)) {
            size_t tl = strcspn(t, seps);
            hit = fly_typo_distance(t, tl, q, ql) <= allow;
            t += tl;
        }
        if (!hit) return false;
        q += ql;
    }
    return true;
}

typedef struct history_filter {
    bool failed, today;
    char dir[64];    /* in:<part of the folder name> */
    char words[300]; /* the rest of the query */
} history_filter_t;

static history_filter_t history_filter_parse(const char *q) {
    history_filter_t f = {};
    size_t n = 0;
    for (q += strspn(q, " "); *q; q += strspn(q, " ")) {
        size_t len = strcspn(q, " ");
        if (len == 7 && strncasecmp(q, "failed:", 7) == 0) f.failed = true;
        else if (len == 6 && strncasecmp(q, "today:", 6) == 0) f.today = true;
        else if (len >= 3 && strncasecmp(q, "in:", 3) == 0) snprintf(f.dir, sizeof(f.dir), "%.*s", (int)len - 3, q + 3);
        else if (n + len + 2 < sizeof(f.words)) n += (size_t)snprintf(f.words + n, sizeof(f.words) - n, "%s%.*s", n ? " " : "", (int)len, q);
        q += len;
    }
    return f;
}

static const fly_session_record_t *find_session_record(const gui_app_t *app, const char *sid) {
    if (!app || !sid || !sid[0]) return nullptr;
    for (size_t i = 0; i < app->session_count; i++) {
        if (strcmp(app->sessions[i].id, sid) == 0) return &app->sessions[i];
    }
    if (app->rt && strcmp(app->rt->session.id, sid) == 0) return &app->rt->session;
    return nullptr;
}

static void format_session_meta_ws(const gui_app_t *app, const fly_session_record_t *sr, char *out, size_t cap) {
    if (!sr || cap == 0) { if (cap > 0) out[0] = '\0'; return; }
    const char *ws_name = nullptr;
    if (app && sr->workspace_id[0]) {
        for (size_t i = 0; i < app->workspace_count; i++) {
            if (strcmp(app->workspaces[i].id, sr->workspace_id) == 0) {
                ws_name = app->workspaces[i].name;
                break;
            }
        }
    }
    char dir[256];
    const char *cwd = sr->cwd[0] ? sr->cwd : "/";
    const char *home = getenv("HOME");
    size_t hlen = home ? strlen(home) : 0;
    if (hlen > 0 && strncmp(cwd, home, hlen) == 0 && (cwd[hlen] == '/' || cwd[hlen] == '\0')) {
        snprintf(dir, sizeof(dir), "~%s", cwd[hlen] ? cwd + hlen : "");
    } else {
        snprintf(dir, sizeof(dir), "%s", cwd);
    }
    size_t max_d = ws_name ? 34u : 48u;
    size_t dlen = strlen(dir);
    if (dlen > max_d) {
        size_t start = dlen - (max_d - 3u);
        while (start < dlen && ((unsigned char)dir[start] & 0xC0) == 0x80) start++;
        char trimmed[64];
        snprintf(trimmed, sizeof(trimmed), "...%s", dir + start);
        snprintf(dir, sizeof(dir), "%s", trimmed);
    }
    uint64_t ts_ms = sr->updated_at_ms > 0 ? sr->updated_at_ms : sr->created_at_ms;
    char ts[32] = "";
    if (ts_ms > 0) {
        time_t sec = (time_t)(ts_ms / 1000u);
        struct tm ltm;
        localtime_r(&sec, &ltm);
        strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M", &ltm);
    }
    if (ts[0] && ws_name) snprintf(out, cap, "%s · [%.20s] %s", ts, ws_name, dir);
    else if (ts[0]) snprintf(out, cap, "%s · %s", ts, dir);
    else if (ws_name) snprintf(out, cap, "[%.20s] %s", ws_name, dir);
    else snprintf(out, cap, "%s", dir);
}

static void format_ws_meta(const fly_workspace_record_t *ws, char *out, size_t cap) {
    if (!ws || cap == 0) { if (cap > 0) out[0] = '\0'; return; }
    fly_session_record_t tmp = {};
    snprintf(tmp.cwd, sizeof(tmp.cwd), "%s", ws->root_path);
    tmp.updated_at_ms = ws->last_opened_ms > 0 ? ws->last_opened_ms : ws->created_at_ms;
    format_session_meta_ws(nullptr, &tmp, out, cap);
}

int collect_palette_items(gui_app_t *app, palette_item_t *out, int max_items) {
    static const palette_item_t k_base[] = {
        { "New session",                     FLY_MOD_LABEL "+N", "/new" },
        { "Switch workspace",                "ws:",    "@ws" },
        { "Review changes",                  "/changes", "/changes" },
        { "Switch model or provider",        "/models",  "/models" },
        { "Change tool approval mode",       "/mode",    "/mode" },
        { "Short output: on or off",         "/short-output", "/short-output" },
        { "Find in this session",            FLY_MOD_LABEL "+Shift+F", "/find" },
        { "Search prompt history",           "Ctrl+R",   "@history" },
        { "Import shell history",            "/history import", "/history import" },
        { "Split into four panes",           "/split",   "/split" },
        { "Settings and API keys",           "/config",  "@config" },
        { "Change folder",                   "/cwd",     "/cwd" },
        { "Rewind files to a checkpoint",    "/rewind",  "/rewind" },
        { "Compact context",                 "/compact", "/compact" },
        { "Fork this session",               "/fork",    "/fork" },
        { "Favorites",                       "/favorites", "/favorites" },
        { "Pinned item",                     "",         "@drawer" },
        { "Show or hide the outline",        FLY_MOD_LABEL "+B", "@sidebar" },
        { "Change thinking level",           "",         "@thinking" },
        { "Token use and cost",              "/stats",   "/stats" },
        { "Context breakdown",               "/ctx",     "/ctx" },
        { "Session branch tree",             "/tree",    "/tree" },
        { "Active plan",                     "/plan",    "/plan" },
        { "Memory across sessions",          "/memory",  "/memory" },
        { "Name this session automatically", "/title",   "/title" },
        { "Export session...",               "/export",  "/export" },
        { "Export as Markdown",              "/export",  "/export markdown" },
        { "Export as HTML",                  "/export",  "/export html" },
        { "Export as JSON",                  "/export",  "/export json" },
        { "Export as Word (.docx)",          "/export",  "/export docx" },
        { "Theme: system, dark or light",    "/theme",   "/theme" },
        { "Style: crisp or warm",            "/vibe",    "/vibe" },
        { "Syntax highlight themes",         "/syntax",  "/syntax" },
        { "Isolate panes in git worktrees",  "/worktree on", "/worktree on" },
        { "Clear visible messages",          "/clear",   "/clear" },
        { "Delete this session",             "/delete-session", "/delete-session" },
        { "Map of this repo",                "/map",     "/map" },
        { "MCP servers",                     "/mcp",     "/mcp" },
        { "Reload MCP servers",              "/mcp reload", "/mcp reload" },
        { "Language servers",                "/lsp",     "/lsp" },
        { "Project trust",                   "/trust",   "/trust" },
        { "Commands that run without asking", "/allow",     "/allow" },
        { "Prompt templates",                "/templates", "/templates" },
        { "Guardrail rules",                 "/guardrails", "/guardrails" },
        { "Debug logs",                      "/logs",    "/logs" },
        { "Tour",                            "/tour",    "/tour" },
        { "Help",                            "/help",    "/help" },
        { "Documentation",                   "/docs",    "/docs" },
        { "Mini-app panel",                  "/app",     "/app" },
        { "List mini-apps",                  "/apps",    "/apps" },
        { "Rebuild and reload fly",          "/reload",  "/reload" },
        { "Reload an ext/ module",           "/hot",     "/hot" },
        { "How to extend fly",               "/extend-demo", "/extend-demo" },
        { "Demo: charts and flamegraph",     "/charts",  "/charts" },
        { "Demo: all visuals",               "/viz",     "/viz" },
        { "Demo: widget card",               "/widget",  "/widget" },
        { "Demo: architecture graph",        "/graph",   "/graph" },
        { "Demo: sortable table",            "/table",   "/table" },
        { "Demo: Indic scripts",             "/indic",   "/indic" },
        { "Demo: diff",                      "/diff",    "/diff" },
        { "Demo: image",                     "/image",   "/image" },
        { "Demo: SVG",                       "/svg",     "/svg" },
        { "Demo: Markdown",                  "/md",      "/md" },
    };
    static int scores[FLY_PALETTE_MAX]; /* UI thread only */
    if (max_items > FLY_PALETTE_MAX) max_items = FLY_PALETTE_MAX;
    int n = 0;
    const char *q = app->palette_buf;
    bool only_sessions = (strncasecmp(q, "session:", 8) == 0);
    if (only_sessions) q += 8;
    bool only_ws = (strncasecmp(q, "ws:", 3) == 0);
    if (only_ws) q += 3;
    bool only_history = (strncasecmp(q, "history:", 8) == 0);
    if (only_history) q += 8;
    while (*q == ' ') q++;
    if (only_ws) {
        for (size_t i = 0; i < app->workspace_count; i++) {
            const fly_workspace_record_t *ws = &app->workspaces[i];
            palette_item_t it = {};
            snprintf(it.label, sizeof(it.label), "%.*s", (int)fly_utf8_clip(ws->name, strlen(ws->name), sizeof(it.label) - 1), ws->name);
            format_ws_meta(ws, it.sub, sizeof(it.sub));
            bool active = app->rt && strcmp(ws->id, app->rt->workspace.id) == 0;
            snprintf(it.hint, sizeof(it.hint), "%s", active ? "active" : "workspace");
            snprintf(it.cmd, sizeof(it.cmd), "@ws:%s", ws->id);
            n = palette_add(out, scores, n, max_items, &it, q, active ? 200 : 100 - (int)(i < 99 ? i : 99));
        }
        return n;
    }
    if (only_history) {
        history_filter_t f = history_filter_parse(q);
        q = f.words;
        time_t now = time(nullptr);
        struct tm day;
        localtime_r(&now, &day);
        day.tm_hour = day.tm_min = day.tm_sec = 0;
        uint64_t midnight = (uint64_t)mktime(&day) * 1000u;
        /* Second pass, only when nothing matched: allow typing slips. */
        for (int pass = 0; pass < 2 && n == 0; pass++) for (size_t i = app->history.count; i-- > 0;) {
            const history_item_t *hi = &app->history.items[i];
            const char *t = hi->text;
            if ((f.failed && hi->ok != 0) || (f.today && hi->ts_ms < midnight)) continue;
            const char *last = strrchr(hi->dir, '/');
            if (f.dir[0] && !str_contains_ci(last ? last + 1 : hi->dir, f.dir)) continue;
            if (pass == 1 && !typo_match(t + (t[0] == '!'), q)) continue;
            palette_item_t it = {};
            snprintf(it.label, sizeof(it.label), "%.*s", (int)fly_utf8_clip(t, strlen(t), sizeof(it.label) - 1), t);
            for (char *p = it.label; *p; p++) if (*p == '\n') *p = ' ';
            snprintf(it.cmd, sizeof(it.cmd), "@hist:%zu", i);
            if (hi->ok == 0) snprintf(it.hint, sizeof(it.hint), "failed");
            size_t age = app->history.count - i;
            /* This folder first, then recent and often used. shortcut: knows only the last folder of each
             * text, count uses per folder in SQL if common commands rank too low. */
            int bias = strcmp(hi->dir, app->rt->cwd) == 0 ? (q[0] ? 200 : 2000) : 0;
            bias += (hi->uses < 10 ? hi->uses : 10) * 10 + (age < 500 ? 500 - (int)age : 0);
            n = palette_add(out, scores, n, max_items, &it, pass == 0 ? q : "", bias);
        }
        return n;
    }

    /* Four recent sessions sit near the top; the rest appear once something is typed. */
    int shown = 0;
    for (size_t i = 0; i < app->session_count; i++) {
        const fly_session_record_t *sr = &app->sessions[i];
        bool cur = strcmp(sr->id, app->rt->session.id) == 0;
        if (!only_sessions && (cur || (!q[0] && shown >= 4))) continue;
        palette_item_t it = {};
        if (sr->name[0]) snprintf(it.label, sizeof(it.label), "%.*s", (int)fly_utf8_clip(sr->name, strlen(sr->name), sizeof(it.label) - 1), sr->name);
        else snprintf(it.label, sizeof(it.label), "session %.12s", sr->id);
        format_session_meta_ws(app, sr, it.sub, sizeof(it.sub));
        snprintf(it.hint, sizeof(it.hint), "%s", cur ? "current" : "session");
        snprintf(it.cmd, sizeof(it.cmd), "@sess:%s", sr->id);
        bool here = only_sessions && strcmp(sr->cwd, app->rt->cwd) == 0; /* this folder first */
        n = palette_add(out, scores, n, max_items, &it, q, (q[0] ? -20 : 200) + (here ? 30 : 0));
        shown++;
    }
    /* Then sessions that contain the text, once each. */
    for (size_t h = 0; only_sessions && q[0] && h < app->fts_count && n < max_items; h++) {
        const fly_fts_hit_t *hit = &app->fts_hits[h];
        if (app->undo.kind == UNDO_DELETE_SESSION && strcmp(app->undo.sid, hit->session_id) == 0) continue;
        palette_item_t it = {};
        char name[256], line[560];
        snprintf(it.cmd, sizeof(it.cmd), "@sess:%s", hit->session_id);
        bool listed = false;
        for (int k = 0; k < n && !listed; k++) listed = strcmp(out[k].cmd, it.cmd) == 0;
        if (listed) continue;
        snprintf(line, sizeof(line), "%s: %s", grid_session_label(app, hit->session_id, name, sizeof(name)), hit->snippet);
        for (char *p = line; *p; p++) if (*p == '\n' || *p == '\r' || *p == '\t') *p = ' ';
        snprintf(it.label, sizeof(it.label), "%.*s", (int)fly_utf8_clip(line, strlen(line), 72), line);
        format_session_meta_ws(app, find_session_record(app, hit->session_id), it.sub, sizeof(it.sub));
        snprintf(it.hint, sizeof(it.hint), "text match");
        out[n++] = it;
    }
    if (only_sessions) return n;

    bool busy = app->is_streaming;
    for (int s = 0; s < 4; s++) busy = busy || app->qworkers[s].running;
    if (busy) n = palette_add(out, scores, n, max_items, &(palette_item_t){ "Stop all agents", "/stop", "/stop" }, q, 400);

    bool dirty_git = app->git_changes.unstaged_len > 0 || app->git_changes.staged_len > 0 || app->git_changes.untracked_count > 0;
    for (size_t i = 0; i < sizeof(k_base) / sizeof(k_base[0]); i++) {
        int bias = 100 - (int)i;
        if (dirty_git && strcmp(k_base[i].cmd, "/changes") == 0) bias = 350;
        for (int r = 0; r < 4; r++) {
            if (strcmp(app->palette_recent[r], k_base[i].cmd) == 0) bias = 300 - r;
        }
        n = palette_add(out, scores, n, max_items, &k_base[i], q, bias);
    }
    size_t ec = fly_host_command_count(app->rt->ext_state);
    for (size_t i = 0; i < ec; i++) {
        const fly_command_def_t *cd = fly_host_command_at(app->rt->ext_state, i);
        if (!cd || !cd->name) continue;
        palette_item_t it = {};
        snprintf(it.label, sizeof(it.label), "/%s: %s", cd->name, cd->description ? cd->description : "extension command");
        snprintf(it.hint, sizeof(it.hint), "extension");
        snprintf(it.cmd, sizeof(it.cmd), "/%s", cd->name);
        n = palette_add(out, scores, n, max_items, &it, q, 20);
    }
    size_t wc = fly_host_ui_widget_count(app->rt->ext_state);
    for (size_t i = 0; i < wc; i++) {
        const fly_ui_widget_def_t *wd = fly_host_ui_widget_at(app->rt->ext_state, i);
        if (!wd || !wd->name) continue;
        palette_item_t it = {};
        snprintf(it.label, sizeof(it.label), "Mini-app: %s", wd->title ? wd->title : wd->name);
        snprintf(it.hint, sizeof(it.hint), "mini-app");
        snprintf(it.cmd, sizeof(it.cmd), "@ui:%s", wd->name);
        n = palette_add(out, scores, n, max_items, &it, q, 20);
    }
    return n;
}

static void palette_open(gui_app_t *app, const char *prefill) {
    refresh_sessions(app);
    app->show_palette = true;
    app->focus = FOCUS_PALETTE;
    app->palette_sel = 0;
    app->palette_top = 0;
    snprintf(app->palette_buf, sizeof(app->palette_buf), "%s", prefill);
    app->palette_len = strlen(app->palette_buf);
    app->palette_caret = app->palette_len;
    app->show_sess_ctx = false;
    run_fts_search(app);
    input_sel_clear(app);
}

/* Move the selection, wrapping at the ends, and keep it on screen. */
static void palette_move(gui_app_t *app, int dir) {
    palette_item_t items[FLY_PALETTE_MAX];
    int n = collect_palette_items(app, items, FLY_PALETTE_MAX);
    if (n == 0) return;
    app->palette_sel = (app->palette_sel + dir + n) % n;
    if (app->palette_sel < app->palette_top) app->palette_top = app->palette_sel;
    if (app->palette_sel >= app->palette_top + FLY_PALETTE_ROWS) app->palette_top = app->palette_sel - FLY_PALETTE_ROWS + 1;
}

static void exec_palette_cmd(gui_app_t *app, const char *cmd) {
    app->show_palette = false;
    app->show_sess_ctx = false;
    app->palette_buf[0] = '\0';
    app->palette_len = 0;
    app->palette_caret = 0;
    app->palette_sel = 0;
    app->focus = FOCUS_COMPOSER;
    caret_reset(app);
    if (!cmd || !cmd[0]) return;
    if (strncmp(cmd, "@hist:", 6) == 0) {
        size_t hi = strtoul(cmd + 6, nullptr, 10);
        if (hi < app->history.count) {
            char *t = strdup(app->history.items[hi].text); /* composer_replace may grow the list */
            if (t) composer_replace(app, t);
            free(t);
        }
        return;
    }
    if (strncmp(cmd, "@sess:", 6) != 0) {
        int r = 0;
        while (r < 3 && strcmp(app->palette_recent[r], cmd) != 0) r++;
        memmove(app->palette_recent[1], app->palette_recent[0], (size_t)r * sizeof(app->palette_recent[0]));
        snprintf(app->palette_recent[0], sizeof(app->palette_recent[0]), "%s", cmd);
    }
    if (strncmp(cmd, "@sess:", 6) == 0) {
        const char *sid = cmd + 6;
        if (app->is_streaming) {
            snprintf(app->status_msg, sizeof(app->status_msg), "Wait for response or press Esc before switching sessions");
            return;
        }
        open_session_in_ui(app, sid);
        app->show_favorites = false;
        app->stream_scroll_y = 0.0f;
        app->auto_scroll = true;
        refresh_workspace_changes(app);
        return;
    }
    if (strncmp(cmd, "@ws:", 4) == 0) {
        char ocmd[96];
        snprintf(ocmd, sizeof(ocmd), "/workspace open %s", cmd + 4);
        submit_prompt(app, ocmd);
        return;
    }
    if (strcmp(cmd, "@ws") == 0) { palette_open(app, "ws: "); return; }
    if (strcmp(cmd, "@history") == 0) { palette_open(app, "history: "); return; }
    if (strcmp(cmd, "@sidebar") == 0) { app->show_sidebar = !app->show_sidebar; return; }
            if (strcmp(cmd, "@drawer") == 0) {
        if (app->show_drawer && app->drawer_mode == 0) {
            app->show_drawer = false;
        } else {
            app->show_drawer = true;
            app->drawer_mode = 0;
        }
        return;
    }
    if (strcmp(cmd, "@thinking") == 0) { cycle_thinking(app); return; }
    if (strcmp(cmd, "@config") == 0) { open_config_modal(app); return; }
    if (strncmp(cmd, "@ui:", 4) == 0) {
        const char *name = cmd + 4;
        (void)open_mini_app(app, name, "", false);
        return;
    }
    submit_prompt(app, cmd);
}

void emit_ui_icon(gui_app_t *app, fly_ui_icon_id_t id, float sz, Clay_Color c) {
    if (!app || (int)id < 0 || id >= FLY_ICON_COUNT || !app->ui_icons[id]) return;
    if (g_ui_icon_tag_count >= (int)(sizeof(g_ui_icon_tags) / sizeof(g_ui_icon_tags[0]))) return;
    fly_viz_tag_t *vt = &g_ui_icon_tags[g_ui_icon_tag_count++];
    vt->kind = VIZ_UI_ICON;
    vt->ptr = app->ui_icons[id];
    vt->tint = (fly_rgba_t){ c.r / 255.0f, c.g / 255.0f, c.b / 255.0f, c.a / 255.0f };
    CLAY({
        .layout = { .sizing = { CLAY_SIZING_FIXED(sz), CLAY_SIZING_FIXED(sz) } },
        .custom = { .customData = vt },
    }) {}
}

static bool paste_clipboard_image(gui_app_t *app) {
    static const char *const k_mimes[] = { "image/png", "image/jpeg", "image/bmp", "image/gif" };
    for (size_t i = 0; i < sizeof(k_mimes) / sizeof(k_mimes[0]); i++) {
        if (!SDL_HasClipboardData(k_mimes[i])) continue;
        size_t sz = 0;
        void *data = SDL_GetClipboardData(k_mimes[i], &sz);
        if (!data || sz == 0) { if (data) SDL_free(data); continue; }
        uint8_t *rgba = nullptr;
        uint32_t w = 0, h = 0;
        float lw = 0.0f, lh = 0.0f;
        bool dec = fly_img_load_mem((const uint8_t *)data, sz, 520, 420, &rgba, &w, &h, &lw, &lh);
        if (dec && rgba) {
            char sha[65] = { 0 };
            if (app->rt && app->rt->store) {
                (void)fly_store_blob_put(app->rt->store, k_mimes[i], data, sz, sha);
            }
            {
                const char *ext = (i == 0) ? "png" : ((i == 1) ? "jpg" : ((i == 2) ? "bmp" : "gif"));
                char nm[48];
                snprintf(nm, sizeof(nm), "clipboard.%s", ext);
                queue_pending_image(app, nm, k_mimes[i], (const uint8_t *)data, sz);
            }
            SDL_free(data);
            SDL_GPUTexture *tex = fly_gpu_create_image_rgba(&app->gpu, rgba, w, h);
            free(rgba);
            if (tex) {
                const char *ext = (i == 0) ? "png" : ((i == 1) ? "jpg" : ((i == 2) ? "bmp" : "gif"));
                char nm[48];
                snprintf(nm, sizeof(nm), "clipboard.%s", ext);
                fly_ui_block_t *ib = fly_blocks_push_viz(&app->blocks, FLY_BLK_IMAGE, nm, tex, nullptr);
                if (ib) {
                    ib->img_w = lw;
                    ib->img_h = lh;
                    if (sha[0]) snprintf(ib->meta, sizeof(ib->meta), "%ux%u • %.12s", w, h, sha);
                    else snprintf(ib->meta, sizeof(ib->meta), "%ux%u", w, h);
                }
                app->auto_scroll = true;
                snprintf(app->status_msg, sizeof(app->status_msg), "Pasted %s (%ux%u)", nm, w, h);
                return true;
            }
        } else {
            free(rgba);
            SDL_free(data);
        }
    }
    return false;
}

static void update_cursor(gui_app_t *app, float mx, float my) {
    if (!app->cur_arrow) return;
    SDL_Cursor *want = app->cur_arrow;
    int hsplit = -1;

    if (!app->show_export && !app->show_palette && !app->show_ctx_menu) {
        hsplit = app->drag_split_idx >= 0 ? app->drag_split_idx : split_at(app, mx, my);
        if (hsplit >= 0) want = hsplit == 3 ? app->cur_ns : app->cur_ew;
    }
    app->hover_split_idx = hsplit;

    if (want == app->cur_arrow) {
        bool over_link = false;
        if (!app->show_export && !app->show_palette) {
            for (size_t li = 0; li < app->link_hit_count; li++) {
                if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("LinkHit"), (uint32_t)li))) {
                    over_link = true;
                    break;
                }
            }
        }
        if (over_link ||
            Clay_PointerOver(CLAY_ID("SidebarToggle")) ||
            Clay_PointerOver(CLAY_ID("SessionTitleBtn")) ||
            Clay_PointerOver(CLAY_ID("SessionSearchBtn")) ||
            Clay_PointerOver(CLAY_ID("ChangesBtn")) ||
            Clay_PointerOver(CLAY_ID("GridToggle")) ||
            Clay_PointerOver(CLAY_ID("MoreBtn")) ||
            (app->show_more && Clay_PointerOver(CLAY_ID("MoreMenu"))) ||
            Clay_PointerOver(CLAY_ID("ModelPill")) ||
            Clay_PointerOver(CLAY_ID("ModePill")) ||
            Clay_PointerOver(CLAY_ID("ThinkPill")) ||
            Clay_PointerOver(CLAY_ID("CtxPill")) ||
            Clay_PointerOver(CLAY_ID("NewSessionBtn")) ||
            Clay_PointerOver(CLAY_ID("SidebarWorkspace")) ||
            Clay_PointerOver(CLAY_ID("SidebarTabOutline")) ||
            Clay_PointerOver(CLAY_ID("SidebarTabControl")) ||
            Clay_PointerOver(CLAY_ID("SidebarTabSessions")) ||
            (app->show_sidebar && app->sidebar_tab == 1 && Clay_PointerOver(CLAY_ID("ControlList"))) ||
            (app->show_sidebar && app->sidebar_tab == 2 && (app->remote_conn ? app->remote_ws_count : app->workspace_count) > 0 && Clay_PointerOver(CLAY_ID("WsList"))) ||
            (app->show_sidebar && app->sidebar_tab == 2 && (app->remote_conn ? app->remote_session_count : app->session_count) > 0 && Clay_PointerOver(CLAY_ID("SessionsList"))) ||
            (app->show_sidebar && app->sidebar_tab == 0 && app->outline_len > 0 && Clay_PointerOver(CLAY_ID("OutlineList"))) ||
            Clay_PointerOver(CLAY_ID("SendStopBtn"))) {
            want = app->cur_hand;
        } else if (Clay_PointerOver(CLAY_ID("ComposerBox")) ||
                   (app->show_palette && Clay_PointerOver(CLAY_ID("PaletteInput")))) {
            want = app->cur_ibeam;
        } else if (!app->show_favorites && !app->show_export && !app->show_palette && !app->show_ctx_menu) {
            Clay_ElementData sed = Clay_GetElementData(CLAY_ID("Stream"));
            if (sed.found && mx >= sed.boundingBox.x && mx <= sed.boundingBox.x + sed.boundingBox.width &&
                my >= sed.boundingBox.y && my <= sed.boundingBox.y + sed.boundingBox.height) {
                for (size_t i = 0; i < app->sel_line_count; i++) {
                    const sel_line_rec_t *r = &app->sel_lines[i];
                    if (r->h > 0.0f && my >= r->y && my <= r->y + r->h && mx >= r->x && mx <= r->x + r->w) {
                        want = app->cur_ibeam;
                        break;
                    }
                }
            }
        }
    }

    if (want && want != app->cur_active) {
        SDL_SetCursor(want);
        app->cur_active = want;
    }
}

static void delete_block_by_id(gui_app_t *app, uint32_t id) {
    for (size_t i = 0; i < app->blocks.count; i++) {
        fly_ui_block_t *b = &app->blocks.items[i];
        if (b->id != id) continue;
        if ((b->kind == FLY_BLK_IMAGE || b->kind == FLY_BLK_SVG) && b->viz_data) {
            fly_gpu_destroy_image(&app->gpu, (SDL_GPUTexture *)b->viz_data);
            b->viz_data = nullptr;
        }
        if (app->pinned_block_id == id) app->pinned_block_id = 0;
        if (app->selected_block_id == id) app->selected_block_id = 0;
        free(b->text);
        free(b->other_text);
        free(b->args);
        if (b->viz_data && b->viz_free) b->viz_free(b->viz_data);
        if (i + 1 < app->blocks.count) {
            memmove(&app->blocks.items[i], &app->blocks.items[i + 1],
                    (app->blocks.count - i - 1) * sizeof(fly_ui_block_t));
        }
        app->blocks.count--;
        snprintf(app->status_msg, sizeof(app->status_msg), "Removed block");
        break;
    }
}

static void emit_pane_block(gui_app_t *app, const fly_ui_block_t *b, float max_w, Clay_Color accent, Clay_Color dim, Clay_Color red) {
    if (b->kind == FLY_BLK_TOOL || b->kind == FLY_BLK_THINKING) {
        char line[448];
        if (b->is_running) {
            snprintf(line, sizeof(line), "%s  %s  running %.0fs", b->title, b->summary, (double)(fly_now_ms() - b->start_ms) / 1000.0);
        } else {
            snprintf(line, sizeof(line), "%s  %s  %s", b->title, b->summary, b->meta);
        }
        emit_wrapped_text(app, line, strlen(line), FLY_FONT_MONO, 12, max_w, b->is_error ? red : (b->is_running ? accent : dim));
        return;
    }
    if (!b->text || b->len == 0) return;
    /* shortcut: 8 KB per block keeps four busy panes fast; maximize the pane for the rest */
    size_t n = fly_utf8_clip(b->text, b->len, 8192);
    if (b->kind == FLY_BLK_DIFF) {
        emit_wrapped_text(app, b->title, strlen(b->title), FLY_FONT_MONO, 12, max_w, dim);
        emit_diff_lines(app, b->text, n, max_w);
    } else if (b->kind == FLY_BLK_PROSE) {
        emit_markdown_block(app, 0, b->text, n, max_w);
    } else if (b->kind == FLY_BLK_CODE) {
        emit_wrapped_text(app, b->text, n, FLY_FONT_MONO, 12, max_w, dim);
    } else {
        emit_wrapped_text(app, b->text, n, FLY_FONT_UI, 13, max_w, b->kind == FLY_BLK_ERROR ? red : (b->kind == FLY_BLK_USER ? accent : dim));
    }
    if (n < b->len) emit_wrapped_text(app, "Maximize the pane to see the rest", 33, FLY_FONT_UI, 12, max_w, dim);
}

void gui_effective_panel_widths(const gui_app_t *app, float *out_sidebar_w, float *out_drawer_w, float *out_pane_w) {
    float win = fmaxf(320.0f, (float)app->win_w);
    float sw = app->show_sidebar ? app->sidebar_w : 0.0f;
    float dw = 0.0f;
    if (app->show_drawer) {
        if (app->drawer_max) {
            sw = app->show_sidebar ? fminf(sw, fmaxf(140.0f, win * 0.25f)) : 0.0f;
            dw = fmaxf(260.0f, win - sw);
        } else {
            float min_pane = (win >= 640.0f) ? 260.0f : win * 0.35f;
            if (app->show_sidebar) {
                float max_sw = fmaxf(140.0f, win * 0.24f);
                if (sw > max_sw) sw = max_sw;
            }
            float max_dw = fmaxf(260.0f, win - sw - min_pane);
            dw = fminf(fmaxf(260.0f, app->drawer_w), max_dw);
            if (sw + dw > win - min_pane && app->show_sidebar) {
                sw = fmaxf(0.0f, win - dw - min_pane);
            }
        }
    } else if (app->show_sidebar) {
        float max_sw = fmaxf(160.0f, win - 260.0f);
        if (sw > max_sw) sw = max_sw;
    }
    float pw = fmaxf(0.0f, win - sw - dw);
    if (out_sidebar_w) *out_sidebar_w = sw;
    if (out_drawer_w) *out_drawer_w = dw;
    if (out_pane_w) *out_pane_w = pw;
}

/* Text width inside the composer: window minus panels, pane padding, the button(s) and the box padding. */
static float composer_wrap_width(const gui_app_t *app) {
    float w = 0.0f;
    gui_effective_panel_widths(app, nullptr, nullptr, &w);
    return fmaxf(120.0f, w - 70.0f);
}

static bool jump_latest_visible(const gui_app_t *app) {
    return !app->stream_follow && !app->grid_2x2 && !app->show_favorites && app->blocks.count > 0 &&
           !(app->show_drawer && app->drawer_max);
}

static const char *const k_setup_modes[3] = { "ask", "auto", "readonly" };

static bool folder_chosen(const gui_app_t *app) {
    const char *home = getenv("HOME");
    return app->rt->cwd[0] && strcmp(app->rt->cwd, "/") != 0 && !(home && strcmp(app->rt->cwd, home) == 0);
}

/* The last test passed, and it was for the model in use. */
static bool model_verified(const gui_app_t *app) {
    char cur[sizeof(app->model_tested)];
    snprintf(cur, sizeof(cur), "%s|%s", app->rt->model_buf, app->rt->base_url_buf);
    return app->model_test_ok && strcmp(cur, app->model_tested) == 0;
}

/* Setup stays on the empty screen until a first reply has worked. */
static bool setup_visible(const gui_app_t *app) {
    return strcmp(app->rt->cwd, "/") == 0 || !fly_tour_is_done(app->tour_done_mask, FLY_TOUR_ASK);
}

/* Things to try from the empty screen, best first. One goes away once used, so the next can show.
 * "Used" is read from the input history, so /history clear brings them back. */
static const struct { const char *label, *cmd; } k_discover[] = {
    { "Import shell history",   "/history import" },
    { "Run a shell command",    "!" }, /* only typed for you */
    { "Connect tools with MCP", "/mcp" },
};
enum { FLY_DISCOVER_COUNT = sizeof(k_discover) / sizeof(k_discover[0]), FLY_DISCOVER_SHOWN = 3 };

static int discover_items(const gui_app_t *app, int out[FLY_DISCOVER_SHOWN]) {
    bool used[FLY_DISCOVER_COUNT] = {};
    char path[1080];
    used[0] = !shell_history_path(path, sizeof(path));
    for (size_t i = 0; i < app->history.count; i++) {
        const history_item_t *hi = &app->history.items[i];
        if (hi->text[0] != '/' && hi->text[0] != '!') continue;
        for (int k = 0; k < FLY_DISCOVER_COUNT; k++) {
            /* An imported command has no folder, and is not one that was run here. */
            if (!used[k] && strncmp(hi->text, k_discover[k].cmd, strlen(k_discover[k].cmd)) == 0) used[k] = hi->text[0] == '/' || (hi->dir[0] && hi->text[1]);
        }
    }
    int n = 0;
    for (int k = 0; k < FLY_DISCOVER_COUNT && n < FLY_DISCOVER_SHOWN; k++) if (!used[k]) out[n++] = k;
    return n;
}

static void emit_text_button(gui_app_t *app, Clay_ElementId id, const char *label, bool on) {
    CLAY({
        .id = id,
        .layout = { .padding = { 12, 12, 7, 7 } },
        .backgroundColor = (on || Clay_Hovered()) ? app->th.accent_bg : app->th.card_hi,
        .cornerRadius = CLAY_CORNER_RADIUS(7),
        .border = { .color = on ? app->th.accent : app->th.border, .width = { 1, 1, 1, 1, 0 } },
    }) {
        CLAY_TEXT(str_arena_cstr(&app->sarena, label),
                  CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI, .fontSize = 13, .textColor = on ? app->th.accent : app->th.text_hi, .wrapMode = CLAY_TEXT_WRAP_NONE }));
    }
}

typedef struct setup_btn {
    Clay_ElementId id;
    const char    *label;
    bool           on;
} setup_btn_t;

static void emit_setup_row(gui_app_t *app, bool done, const char *title, const char *detail, Clay_Color detail_c,
                           float w, const setup_btn_t *btns, size_t n) {
    CLAY({
        .layout = { .layoutDirection = CLAY_TOP_TO_BOTTOM, .sizing = { CLAY_SIZING_FIXED(w), CLAY_SIZING_FIT(0) }, .padding = { 14, 14, 11, 11 }, .childGap = 8 },
        .backgroundColor = app->th.card,
        .cornerRadius = CLAY_CORNER_RADIUS(9),
        .border = { .color = app->th.border, .width = { 1, 1, 1, 1, 0 } },
    }) {
        CLAY({ .layout = { .layoutDirection = CLAY_LEFT_TO_RIGHT, .childGap = 8, .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } } }) {
            emit_ui_icon(app, done ? FLY_ICON_CHECK : FLY_ICON_CIRCLE, 15.0f, done ? app->th.green : app->th.text_dim);
            CLAY_TEXT(str_arena_cstr(&app->sarena, title), CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI_BOLD, .fontSize = 14, .textColor = app->th.text_hi }));
        }
        emit_wrapped_text(app, detail, strlen(detail), FLY_FONT_UI, 13, w - 28.0f, detail_c);
        CLAY({ .layout = { .layoutDirection = CLAY_LEFT_TO_RIGHT, .childGap = 8 } }) {
            for (size_t i = 0; i < n; i++) emit_text_button(app, btns[i].id, btns[i].label, btns[i].on);
        }
    }
}

static void emit_setup(gui_app_t *app, float w) {
    const gui_theme_t *th = &app->th;
    bool folder = folder_chosen(app), verified = model_verified(app);
    emit_setup_row(app, folder, "Choose a folder",
                   strcmp(app->rt->cwd, "/") == 0 ? "fly reads and edits files in one folder." : app->rt->cwd, th->text_dim, w,
                   &(setup_btn_t){ CLAY_ID("SetupFolder"), folder ? "Change folder" : "Choose folder", !folder }, 1);

    char model[600];
    bool failed = !app->model_test_running && !app->model_test_ok && app->model_test_msg[0];
    if (app->model_test_running || failed || verified) snprintf(model, sizeof(model), "%s: %s", app->rt->model_buf, app->model_test_msg);
    else snprintf(model, sizeof(model), "%s, not tested yet. The test sends one short message.", app->rt->model_buf);
    setup_btn_t mb[2] = {
        { CLAY_ID("SetupTest"), app->model_test_running ? "Testing..." : "Test connection", folder && !verified },
        { CLAY_ID("SetupModel"), "Change model or key", false },
    };
    emit_setup_row(app, verified, "Connect a model", model, failed ? th->red : th->text_dim, w, mb, 2);

    static const char *const k_what[3] = {
        "Ask first: fly waits for your OK before each edit or command.",
        "Auto: fly edits files and runs commands without asking.",
        "Read only: fly can look, but not change anything.",
    };
    static const char *const k_label[3] = { "Ask first", "Auto", "Read only" };
    int cur = app->rt->tool_mode == 1 ? 0 : (app->rt->tool_mode == 2 ? 2 : 1);
    setup_btn_t sb[3];
    for (int i = 0; i < 3; i++) sb[i] = (setup_btn_t){ CLAY_IDI("SetupMode", (uint32_t)i), k_label[i], cur == i };
    emit_setup_row(app, app->mode_chosen, "Choose how much fly can do alone", k_what[cur], th->text_dim, w, sb, 3);
}

#define OUTLINE_ROW_H 24.0f

/* The file a finished edit changed, or null. Diffs the model only proposed do not count.
 * shortcut: files changed by shell commands or MCP tools are not known here, compare git snapshots per turn if they matter. */
static const char *block_changed_file(const fly_ui_block_t *b) {
    if (!b->file_path[0] || b->is_error || b->is_running) return nullptr;
    if (b->kind == FLY_BLK_TOOL) return strcmp(b->title, "edit") == 0 || strcmp(b->title, "write") == 0 ? b->file_path : nullptr;
    if (b->kind != FLY_BLK_DIFF) return nullptr;
    bool rejected = false;
    for (size_t i = 0; i < sizeof(b->hunk_state); i++) {
        if (b->hunk_state[i] == 1) return b->file_path;
        rejected = rejected || b->hunk_state[i] == -1;
    }
    return !rejected && strcmp(b->meta, "ok") == 0 ? b->file_path : nullptr; /* "ok": an edit from a reopened session */
}

static fly_block_stream_t *outline_blocks(gui_app_t *app) {
    return app->grid_2x2 && app->qworkers[app->grid_active].running ? &app->grid_blocks[app->grid_active] : &app->blocks;
}

/* One row per prompt, then each file changed (once per prompt) and each error. */
static void outline_build(gui_app_t *app) {
    const fly_block_stream_t *bs = outline_blocks(app);
    size_t turn = 0;
    app->outline_len = 0;
    for (size_t i = 0; i < bs->count; i++) {
        const fly_ui_block_t *b = &bs->items[i];
        outline_row_t row = { .block = (uint32_t)i };
        const char *file = block_changed_file(b);
        if (b->kind == FLY_BLK_USER) {
            row.kind = OUTLINE_PROMPT;
            turn = app->outline_len;
        } else if (b->is_error || b->kind == FLY_BLK_ERROR) {
            row.kind = OUTLINE_ERROR;
        } else if (file) {
            row.kind = OUTLINE_FILE;
            bool seen = false;
            for (size_t k = turn; k < app->outline_len && !seen; k++) {
                seen = app->outline[k].kind == OUTLINE_FILE && strcmp(bs->items[app->outline[k].block].file_path, file) == 0;
            }
            if (seen) continue;
        } else {
            continue;
        }
        if (app->outline_len == app->outline_cap) {
            size_t cap = app->outline_cap ? app->outline_cap * 2 : 64;
            outline_row_t *g = realloc(app->outline, cap * sizeof(*g));
            if (!g) return;
            app->outline = g;
            app->outline_cap = cap;
        }
        app->outline[app->outline_len++] = row;
    }
}

static void outline_label(const gui_app_t *app, const fly_ui_block_t *b, outline_kind_t kind, char *out, size_t cap) {
    const char *t = b->text ? b->text : "";
    while (*t == ' ' || *t == '\n' || *t == '\r' || *t == '\t') t++;
    int n = (int)fly_utf8_clip(t, strcspn(t, "\r\n"), 200);
    if (kind == OUTLINE_FILE) {
        size_t cl = strlen(app->rt->cwd);
        bool inside = cl > 1 && strncmp(b->file_path, app->rt->cwd, cl) == 0 && b->file_path[cl] == '/';
        snprintf(out, cap, "%s", b->file_path + (inside ? cl + 1 : 0));
    } else if (kind == OUTLINE_PROMPT) {
        if (n > 0) snprintf(out, cap, "%.*s", n, t);
        else snprintf(out, cap, "(no text)");
    } else if (b->kind == FLY_BLK_ERROR) {
        snprintf(out, cap, "%s: %.*s", b->title, n, t);
    } else {
        snprintf(out, cap, "Failed: %s %s", b->title, b->summary);
    }
}

/* Shorten to fit, at the start for paths so the file name stays visible. */
static Clay_String fit_text(gui_app_t *app, const char *text, uint16_t font, uint16_t size, float max_w, bool keep_end) {
    size_t len = strlen(text);
    const fly_shaped_line_t *sl = fly_text_shape(&app->te, text, len, font, size);
    if (sl->width <= max_w) return str_arena_cstr(&app->sarena, text);
    float room = fmaxf(0.0f, max_w - 16.0f);
    size_t at = fly_text_hit_test(sl, text, len, keep_end ? sl->width - room : room);
    char buf[640];
    if (keep_end) snprintf(buf, sizeof(buf), "...%s", text + at);
    else snprintf(buf, sizeof(buf), "%.*s...", (int)at, text);
    return str_arena_cstr(&app->sarena, buf);
}

/* --- Control tab: Global settings and this project's share of them ---
 * shortcut: counts are cached and rebuilt on cwd/session/tool changes or when the tab is clicked again;
 * a /allow or /trust typed in the composer therefore shows up after switching tabs. */

enum { CACT_ALLOW, CACT_GUARDRAILS, CACT_MCP, CACT_SKILLS, CACT_CONFIG, CACT_MODE, CACT_SHORT, CACT_TRUST, CACT_CWD, CACT_COUNT };

/* Selects the next {name} after the caret, starting over at the end, so typing replaces it. */
static bool placeholder_next(gui_app_t *app) {
    if (app->focus != FOCUS_COMPOSER || app->input_buf[0] == '!') return false; /* braces mean something in a shell */
    const char *s = app->input_buf;
    size_t len = app->input_len, best = SIZE_MAX, best_end = 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] != '{') continue;
        size_t e = i + 1;
        while (e < len && (isalnum((unsigned char)s[e]) || s[e] == '_' || s[e] == '-' || (unsigned char)s[e] >= 0x80)) e++;
        if (e == i + 1 || e >= len || s[e] != '}') continue;
        if (best != SIZE_MAX && i < app->input_caret) continue;
        best = i;
        best_end = e + 1;
        if (i >= app->input_caret) break;
    }
    if (best == SIZE_MAX) return false;
    app->input_sel_active = true;
    app->input_sel_focus = FOCUS_COMPOSER;
    app->input_sel_anchor = best;
    app->input_caret = best_end;
    return true;
}

static void template_insert(gui_app_t *app, const char *name, const char *body) {
    if (app == nullptr || body == nullptr) return;
    snprintf(app->input_buf, sizeof(app->input_buf), "%s", body);
    app->input_len = strlen(app->input_buf);
    app->input_caret = app->input_len;
    input_sel_clear(app);
    app->history.cursor = (int)app->history.count;
    app->ghost[0] = app->ghost_for[0] = '\0';
    app->focus = FOCUS_COMPOSER;
    app->input_caret = 0;
    bool fill = placeholder_next(app);
    if (!fill) app->input_caret = app->input_len;
    snprintf(app->status_msg, sizeof(app->status_msg), fill ? "%s: type to fill in, Tab for next" : "Template %s is in the composer. Edit it, then Enter", name);
}

/* One click: a timestamped copy of the database and config under ~/.fly/backups/. */
static void control_backup_now(gui_app_t *app) {
    fly_runtime_t *rt = app->rt;
    if (rt == nullptr || rt->store == nullptr || rt->db_path[0] == '\0' || strcmp(rt->db_path, ":memory:") == 0) {
        snprintf(app->status_msg, sizeof(app->status_msg), "Backup needs the real history database");
        return;
    }
    const char *home = getenv("HOME");
    if (home == nullptr || home[0] == '\0') {
        snprintf(app->status_msg, sizeof(app->status_msg), "No home folder, so nowhere to back up to");
        return;
    }
    char nested[1200], base[1200], dir[1300], dest[1400];
    snprintf(nested, sizeof(nested), "%s/.fly", home);
    (void)mkdir(nested, 0700);
    snprintf(base, sizeof(base), "%s/backups", nested);
    (void)mkdir(base, 0700);
    time_t sec = time(nullptr);
    struct tm tm;
    localtime_r(&sec, &tm);
    char ts[32];
    strftime(ts, sizeof(ts), "%Y%m%d-%H%M%S", &tm);
    dir[0] = '\0';
    for (int suffix = 1; suffix < 100; suffix++) {
        if (suffix == 1) snprintf(dir, sizeof(dir), "%s/%s", base, ts);
        else snprintf(dir, sizeof(dir), "%s/%s-%d", base, ts, suffix);
        if (mkdir(dir, 0700) == 0) break;
        dir[0] = '\0';
    }
    if (dir[0] == '\0') {
        snprintf(app->status_msg, sizeof(app->status_msg), "Could not create a backup folder");
        return;
    }
    snprintf(dest, sizeof(dest), "%s/fly.db", dir);
    if (fly_store_backup_db(rt->store, dest) != FLY_OK) {
        snprintf(app->status_msg, sizeof(app->status_msg), "Backup failed while copying the database");
        return;
    }
    bool cfg_ok = false;
    char src[1300], dst[1400];
    snprintf(src, sizeof(src), "%s/config.toml", nested);
    snprintf(dst, sizeof(dst), "%s/config.toml", dir);
    FILE *in = fopen(src, "rb"), *out = in != nullptr ? fopen(dst, "wb") : nullptr;
    if (in != nullptr && out != nullptr) {
        char buf[8192];
        size_t got;
        cfg_ok = true;
        while ((got = fread(buf, 1, sizeof(buf), in)) > 0) {
            if (fwrite(buf, 1, got, out) != got) cfg_ok = false;
        }
    }
    if (in != nullptr) fclose(in);
    if (out != nullptr) fclose(out);
    snprintf(app->status_msg, sizeof(app->status_msg), "Backed up to %s%s", dir, cfg_ok ? " (database and config.toml)" : " (database only)");
}

static void control_rebuild(gui_app_t *app) {
    fly_runtime_t *rt = app->rt;
    if (rt == nullptr) return;
    if (strcmp(app->control_key_cwd, rt->cwd) == 0 && strcmp(app->control_key_session, rt->session.id) == 0 &&
        app->control_key_tools == rt->agent.tools_len && app->control_key_mcp == rt->mcp_servers_len) return;
    snprintf(app->control_key_cwd, sizeof(app->control_key_cwd), "%s", rt->cwd);
    snprintf(app->control_key_session, sizeof(app->control_key_session), "%s", rt->session.id);
    app->control_key_tools = rt->agent.tools_len;
    app->control_key_mcp = rt->mcp_servers_len;
    app->control_agents_len = 0;
    app->control_agents_blocked = false;
    app->control_skills_len = 0;
    app->control_allow_project = app->control_allow_session = app->control_memory_project = 0;
    snprintf(app->control_trust, sizeof(app->control_trust), "unset");
    if (rt->store != nullptr && fly_store_trust_get(rt->store, fly_runtime_trust_key(rt), app->control_trust) != FLY_OK) {
        snprintf(app->control_trust, sizeof(app->control_trust), "unset");
    }
    app->control_agents_blocked = strcmp(app->control_trust, "deny") == 0;
    /* Same walk as the prompt builder in runtime.c, root first. */
    if (!app->control_agents_blocked && rt->cwd[0] != '\0' && strcmp(rt->cwd, "/") != 0) {
        const char *home = getenv("HOME");
        char dirs[16][1024];
        int ndirs = 0;
        char cur[1024];
        snprintf(cur, sizeof(cur), "%s", rt->cwd);
        while (ndirs < 16 && cur[0] != '\0' && strcmp(cur, "/") != 0) {
            snprintf(dirs[ndirs++], sizeof(dirs[0]), "%s", cur);
            if (home != nullptr && home[0] != '\0' && strcmp(cur, home) == 0) break;
            char *sl = strrchr(cur, '/');
            if (sl == nullptr || sl == cur) break;
            *sl = '\0';
        }
        static const char *const k_names[] = { "AGENTS.md", "CLAUDE.md", ".fly/AGENTS.md", ".claude/AGENTS.md",
                                               ".codex/AGENTS.md", ".opencode/AGENTS.md", ".agents/AGENTS.md" };
        for (int i = ndirs - 1; i >= 0; i--) {
            for (size_t k = 0; k < sizeof(k_names) / sizeof(k_names[0]); k++) {
                char path[1152];
                struct stat st;
                snprintf(path, sizeof(path), "%s/%s", dirs[i], k_names[k]);
                if (app->control_agents_len < FLY_CONTROL_MAX && stat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
                    snprintf(app->control_agents[app->control_agents_len++], sizeof(app->control_agents[0]), "%s", path);
                }
            }
        }
    }
    app->control_skills_len = fly_runtime_discover_skills(rt, app->control_skills, FLY_CONTROL_MAX);
    if (rt->store != nullptr) {
        fly_allow_rule_t *rules = nullptr;
        size_t n = 0;
        char dir[1024];
        bool have_dir = fly_allow_dir(rt->cwd, dir);
        if (fly_store_allow_list(rt->store, rt->session.id, &rules, &n) == FLY_OK) {
            for (size_t i = 0; i < n; i++) {
                if (rules[i].session_id[0] != '\0') app->control_allow_session++;
                else if (have_dir && strcmp(rules[i].dir, dir) == 0) app->control_allow_project++;
            }
        }
        fly_allow_rule_array_free(rules, n);
        char mscope_buf[96];
        const char *scope = fly_runtime_memory_scope(rt, mscope_buf, sizeof(mscope_buf));
        fly_memory_record_t *items = nullptr;
        size_t cnt = 0;
        if (fly_store_memory_list(rt->store, scope, 128, &items, &cnt) == FLY_OK) app->control_memory_project = cnt;
        fly_memory_record_array_free(items, cnt);
        fly_template_array_free(app->control_templates, app->control_templates_len);
        app->control_templates = nullptr;
        app->control_templates_len = 0;
        (void)fly_store_template_list(rt->store, &app->control_templates, &app->control_templates_len);
    }
}

static void control_head(gui_app_t *app, int sec, uint32_t bit, const char *title, const char *right) {
    const gui_theme_t *th = &app->th;
    bool open = (app->control_open & bit) != 0;
    CLAY({
        .id = CLAY_IDI("ControlRow", (uint32_t)sec),
        .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(28) }, .padding = { 8, 8, 0, 0 },
                    .childAlignment = { .y = CLAY_ALIGN_Y_CENTER }, .childGap = 6 },
        .backgroundColor = Clay_Hovered() ? th->card_hi : (Clay_Color){ 0, 0, 0, 0 },
        .cornerRadius = CLAY_CORNER_RADIUS(5),
    }) {
        emit_ui_icon(app, open ? FLY_ICON_CHEVRON_DOWN : FLY_ICON_CHEVRON_RIGHT, 12.0f, th->text_dim);
        CLAY_TEXT(str_arena_cstr(&app->sarena, title),
                  CLAY_TEXT_CONFIG({ .fontId = open ? FLY_FONT_UI_BOLD : FLY_FONT_UI, .fontSize = 13, .textColor = th->text_hi }));
        CLAY({ .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(1) } } }) {}
        if (right[0] != '\0') {
            CLAY_TEXT(str_arena_cstr(&app->sarena, right),
                      CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = th->text_dim }));
        }
    }
}

static void control_line(gui_app_t *app, float w, const char *text, bool mono, Clay_Color color) {
    CLAY({ .layout = { .layoutDirection = CLAY_TOP_TO_BOTTOM, .padding = { 26, 10, 2, 2 } } }) {
        emit_wrapped_text(app, text, strlen(text), mono ? FLY_FONT_MONO : FLY_FONT_UI, 12, w - 36.0f, color);
    }
}

static void control_action(gui_app_t *app, int act, const char *label) {
    const gui_theme_t *th = &app->th;
    CLAY({ .layout = { .padding = { 26, 8, 3, 3 } } }) {
        CLAY({
            .id = CLAY_IDI("ControlAct", (uint32_t)act),
            .layout = { .padding = { 9, 9, 4, 4 } },
            .backgroundColor = Clay_Hovered() ? th->accent_bg : th->card,
            .cornerRadius = CLAY_CORNER_RADIUS(5),
        }) {
            CLAY_TEXT(str_arena_cstr(&app->sarena, label),
                      CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI, .fontSize = 12, .textColor = th->accent }));
        }
    }
}

static void control_label(gui_app_t *app, const char *text) {
    const gui_theme_t *th = &app->th;
    CLAY({ .layout = { .padding = { 8, 8, 8, 2 } } }) {
        CLAY_TEXT(str_arena_cstr(&app->sarena, text),
                  CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI_BOLD, .fontSize = 11, .textColor = th->text_dim }));
    }
}

static const char *path_basename_or_root(const char *path) {
    if (!path || !path[0]) return "/";
    size_t len = strlen(path);
    while (len > 1 && path[len - 1] == '/') len--;
    if (len == 1 && path[0] == '/') return "/";
    const char *slash = path + len;
    while (slash > path && slash[-1] != '/') slash--;
    return slash;
}

static void emit_control(gui_app_t *app, float w) {
    const gui_theme_t *th = &app->th;
    fly_runtime_t *rt = app->rt;
    control_rebuild(app);
    char num[48], line[640];
    size_t project_skills = 0;
    for (size_t i = 0; i < app->control_skills_len; i++) {
        if (strcmp(app->control_skills[i].scope, "project") == 0) project_skills++;
    }
    const char *mode_word = rt->tool_mode == 1 ? "ask" : (rt->tool_mode == 2 ? "readonly" : "auto");
    CLAY({
        .id = CLAY_ID("ControlList"),
        .layout = { .layoutDirection = CLAY_TOP_TO_BOTTOM, .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_GROW(0) } },
        .clip = { .vertical = true, .childOffset = Clay_GetScrollOffset() },
    }) {
        control_label(app, "GLOBAL");
        snprintf(num, sizeof(num), "%zu", rt->agent.tools_len);
        control_head(app, 0, CTRL_TOOLS, "Agent tools", num);
        if ((app->control_open & CTRL_TOOLS) != 0) {
            if (rt->agent.tools_len == 0) control_line(app, w, "No tools registered.", false, th->text_dim);
            for (size_t i = 0; i < rt->agent.tools_len; i++) {
                control_line(app, w, rt->agent.tools[i].name ? rt->agent.tools[i].name : "?", true, th->text_hi);
            }
            snprintf(line, sizeof(line), "Run without asking: %zu rule(s) here, %zu for this session", app->control_allow_project, app->control_allow_session);
            control_line(app, w, line, false, th->text_dim);
            control_action(app, CACT_ALLOW, "Allow rules  /allow");
            control_action(app, CACT_GUARDRAILS, "Guardrails  /guardrails");
        }
        snprintf(num, sizeof(num), "%s", app->control_agents_blocked ? "blocked" : "");
        if (!app->control_agents_blocked) snprintf(num, sizeof(num), "%zu", app->control_agents_len);
        control_head(app, 1, CTRL_AGENTS, "AGENTS.md files", num);
        if ((app->control_open & CTRL_AGENTS) != 0) {
            if (app->control_agents_blocked) {
                control_line(app, w, "Not loaded: this folder's trust is deny. Change it with /trust.", false, th->red);
            } else if (app->control_agents_len == 0) {
                control_line(app, w, "No AGENTS.md or CLAUDE.md from here up to your home folder.", false, th->text_dim);
            } else {
                for (size_t i = 0; i < app->control_agents_len; i++) {
                    CLAY({
                        .id = CLAY_IDI("ControlAgent", (uint32_t)i),
                        .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(24) }, .padding = { 26, 10, 0, 0 },
                                    .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } },
                        .backgroundColor = Clay_Hovered() ? th->card_hi : (Clay_Color){ 0, 0, 0, 0 },
                        .cornerRadius = CLAY_CORNER_RADIUS(5),
                    }) {
                        CLAY_TEXT(fit_text(app, app->control_agents[i], FLY_FONT_MONO, 12, w - 36.0f, true),
                                  CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .wrapMode = CLAY_TEXT_WRAP_NONE, .textColor = th->accent }));
                    }
                }
                control_line(app, w, "Loaded root-first into every prompt. Click a file to open it.", false, th->text_dim);
            }
        }
        if (rt->mcp_servers_len > 0) snprintf(num, sizeof(num), "%zu", rt->mcp_servers_len);
        else if (rt->mcp_commands_len > 0) snprintf(num, sizeof(num), "0 of %zu", rt->mcp_commands_len);
        else snprintf(num, sizeof(num), "0");
        control_head(app, 2, CTRL_MCP, "MCP servers", num);
        if ((app->control_open & CTRL_MCP) != 0) {
            if (rt->mcp_servers_len == 0) {
                control_line(app, w, rt->mcp_commands_len > 0 ? "Configured, but none connected. See Settings > MCP."
                                                             : "No MCP servers. Add one in Settings > MCP.", false, th->text_dim);
            }
            for (size_t i = 0; i < rt->mcp_servers_len; i++) {
                const fly_mcp_server_t *ms = rt->mcp_servers[i];
                snprintf(line, sizeof(line), "%s — %s, %zu tool(s)", fly_mcp_server_name(ms), fly_mcp_server_protocol(ms), fly_mcp_server_tool_count(ms));
                control_line(app, w, line, false, th->text_hi);
            }
            control_action(app, CACT_MCP, "Details  /mcp");
        }
        snprintf(num, sizeof(num), "%zu", app->control_skills_len);
        control_head(app, 3, CTRL_SKILLS, "Skills", num);
        if ((app->control_open & CTRL_SKILLS) != 0) {
            if (app->control_skills_len == 0) {
                control_line(app, w, "No SKILL.md in your ~/.fly/skills or in this project.", false, th->text_dim);
            }
            for (size_t i = 0; i < app->control_skills_len; i++) {
                const fly_skill_entry_t *sk = &app->control_skills[i];
                snprintf(line, sizeof(line), "%s  [%s/%s]", sk->name, sk->harness, sk->scope);
                CLAY({
                    .id = CLAY_IDI("ControlSkill", (uint32_t)i),
                    .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(24) }, .padding = { 26, 10, 0, 0 },
                                .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } },
                    .backgroundColor = Clay_Hovered() ? th->card_hi : (Clay_Color){ 0, 0, 0, 0 },
                    .cornerRadius = CLAY_CORNER_RADIUS(5),
                }) {
                    CLAY_TEXT(fit_text(app, line, FLY_FONT_UI, 12, w - 36.0f, false),
                              CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI, .fontSize = 12, .wrapMode = CLAY_TEXT_WRAP_NONE, .textColor = th->text_hi }));
                }
            }
            control_action(app, CACT_SKILLS, "List  /skills");
        }
        snprintf(num, sizeof(num), "%zu", app->control_templates_len);
        control_head(app, 7, CTRL_TEMPLATES, "Prompt templates", num);
        if ((app->control_open & CTRL_TEMPLATES) != 0) {
            if (app->control_templates_len == 0) {
                control_line(app, w, "No templates yet. Save one with /template save <name> <text>.", false, th->text_dim);
            }
            for (size_t i = 0; i < app->control_templates_len; i++) {
                const fly_template_record_t *tp = &app->control_templates[i];
                CLAY({
                    .id = CLAY_IDI("ControlTpl", (uint32_t)i),
                    .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(24) }, .padding = { 26, 10, 0, 0 },
                                .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } },
                    .backgroundColor = Clay_Hovered() ? th->card_hi : (Clay_Color){ 0, 0, 0, 0 },
                    .cornerRadius = CLAY_CORNER_RADIUS(5),
                }) {
                    CLAY_TEXT(fit_text(app, tp->name, FLY_FONT_UI_BOLD, 12, w - 36.0f, false),
                              CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI_BOLD, .fontSize = 12, .wrapMode = CLAY_TEXT_WRAP_NONE, .textColor = th->accent }));
                }
                char first[128];
                size_t fl = tp->body ? strcspn(tp->body, "\n") : 0;
                if (fl >= sizeof(first)) fl = sizeof(first) - 1;
                memcpy(first, tp->body ? tp->body : "", fl);
                first[fl] = '\0';
                control_line(app, w, first, true, th->text_dim);
            }
            control_line(app, w, "Click a name to put it in the composer. /templates lists them all.", false, th->text_dim);
        }
        control_head(app, 4, CTRL_DEFAULTS, "Session defaults", mode_word);
        if ((app->control_open & CTRL_DEFAULTS) != 0) {
            snprintf(line, sizeof(line), "Model: %s / %s", rt->provider_buf, rt->model_buf);
            if (rt->active_profile[0]) {
                size_t at = strlen(line);
                snprintf(line + at, sizeof(line) - at, " (profile %s)", rt->active_profile);
            }
            control_line(app, w, line, false, th->text_hi);
            if (rt->aux_model_buf[0]) {
                snprintf(line, sizeof(line), "Aux model: %s / %s", rt->aux_provider_buf, rt->aux_model_buf);
                control_line(app, w, line, false, th->text_dim);
            }
            snprintf(line, sizeof(line), "Thinking: %s", thinking_name(rt->agent.config.thinking_level));
            control_line(app, w, line, false, th->text_hi);
            snprintf(line, sizeof(line), "Tool mode: %s — %s", mode_word,
                     rt->tool_mode == 1 ? "fly asks first; read-only commands and your rules run without asking"
                     : rt->tool_mode == 2 ? "bash, script, write and edit are blocked unless tool_allow matches"
                                          : "tools run without asking");
            control_line(app, w, line, false, th->text_hi);
#ifdef __APPLE__
            control_line(app, w, fly_toml_get_bool(&rt->config, rt->tool_mode == 0 ? "sandbox_auto" : "sandbox_allowed", rt->tool_mode != 0)
                                     ? "Sandbox: on for commands that run without asking" : "Sandbox: off in this mode", false, th->text_hi);
#endif
            control_line(app, w, rt->tool_env.full_output ? "Short output: off, the model reads full command output" : "Short output: on, long command output is shortened for the model", false, th->text_hi);
            if (strcmp(rt->provider_buf, "anthropic") == 0) control_line(app, w, rt->prov_rt.no_prompt_cache ? "Prompt caching: off" : "Prompt caching: on", false, th->text_hi);
            control_action(app, CACT_CONFIG, "Settings  /config");
            control_action(app, CACT_MODE, "Cycle tool mode  /mode");
            control_action(app, CACT_SHORT, rt->tool_env.full_output ? "Turn on short output  /short-output" : "Turn off short output  /short-output");
        }
        control_label(app, "THIS PROJECT");
        if (rt->workspace.id[0]) {
            char wline[192];
            snprintf(wline, sizeof(wline), "Workspace: %s", rt->workspace.name);
            control_line(app, w, wline, false, th->accent);
        } else {
            char fline[192];
            snprintf(fline, sizeof(fline), "Folder: %s", path_basename_or_root(rt->cwd));
            control_line(app, w, fline, false, th->text_dim);
        }
        control_line(app, w, rt->cwd[0] ? rt->cwd : "(no folder)", true, th->text_dim);
        control_head(app, 5, CTRL_PROJECT, "Project defaults", app->control_trust);
        if ((app->control_open & CTRL_PROJECT) != 0) {
            snprintf(line, sizeof(line), "Folder trust: %s", app->control_trust);
            control_line(app, w, line, false, th->text_hi);
            if (rt->session.model_id[0]) {
                snprintf(line, sizeof(line), "This session pins: %s / %s", rt->session.model_provider, rt->session.model_id);
            } else {
                snprintf(line, sizeof(line), "Model: Global (this session has no pin)");
            }
            control_line(app, w, line, false, th->text_hi);
            snprintf(line, sizeof(line), "Thinking: %s", rt->session.thinking_level[0] ? rt->session.thinking_level : "Global");
            control_line(app, w, line, false, th->text_hi);
            snprintf(line, sizeof(line), "Memories for this folder: %zu", app->control_memory_project);
            control_line(app, w, line, false, th->text_dim);
            snprintf(line, sizeof(line), "Allow rules: %zu for this folder, %zu for this session", app->control_allow_project, app->control_allow_session);
            control_line(app, w, line, false, th->text_dim);
            control_action(app, CACT_TRUST, "Trust  /trust");
            control_action(app, CACT_CWD, "Folder  /cwd");
        }
        control_head(app, 6, CTRL_INHERITED, "Inherited", "");
        if ((app->control_open & CTRL_INHERITED) != 0) {
            control_line(app, w, rt->session.model_id[0] ? "Model and thinking: this session's pin wins." : "Model and thinking: Global defaults.", false, th->text_hi);
            control_line(app, w, "Tool mode: Global, until you change it here with /mode.", false, th->text_hi);
            snprintf(line, sizeof(line), "Tools and MCP: the Global list (%zu tools, %zu server(s))", rt->agent.tools_len, rt->mcp_servers_len);
            control_line(app, w, line, false, th->text_hi);
            snprintf(line, sizeof(line), "Skills: Global, plus %zu from this project", project_skills);
            control_line(app, w, line, false, th->text_hi);
            if (app->control_agents_blocked) control_line(app, w, "Project files: none loaded (trust is deny).", false, th->red);
            else {
                snprintf(line, sizeof(line), "Project files: %zu AGENTS.md/CLAUDE.md loaded from this folder upward", app->control_agents_len);
                control_line(app, w, line, false, th->text_hi);
            }
            snprintf(line, sizeof(line), "Allow rules: %zu in this folder, %zu in this session only", app->control_allow_project, app->control_allow_session);
            control_line(app, w, line, false, th->text_dim);
        }
        CLAY({
            .id = CLAY_IDI("ControlRow", 8),
            .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(28) }, .padding = { 8, 8, 0, 0 },
                        .childAlignment = { .y = CLAY_ALIGN_Y_CENTER }, .childGap = 6 },
            .backgroundColor = Clay_Hovered() ? th->card_hi : (Clay_Color){ 0, 0, 0, 0 },
            .cornerRadius = CLAY_CORNER_RADIUS(5),
        }) {
            CLAY_TEXT(CLAY_STRING("Backup"), CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI, .fontSize = 13, .textColor = th->text_hi }));
            CLAY({ .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(1) } } }) {}
            CLAY_TEXT(CLAY_STRING("now"), CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = th->text_dim }));
        }
        control_line(app, w, "Copies the database and config.toml to ~/.fly/backups/<time>/.", false, th->text_dim);
    }
}

static bool control_click(gui_app_t *app) {
    if (!app->show_sidebar || app->sidebar_tab != 1) return false;
    if (Clay_PointerOver(CLAY_IDI("ControlRow", 8))) {
        control_backup_now(app);
        return true;
    }
    static const uint32_t k_bits[8] = { CTRL_TOOLS, CTRL_AGENTS, CTRL_MCP, CTRL_SKILLS, CTRL_DEFAULTS, CTRL_PROJECT, CTRL_INHERITED, CTRL_TEMPLATES };
    for (size_t i = 0; i < 8; i++) {
        if (!Clay_PointerOver(CLAY_IDI("ControlRow", (uint32_t)i))) continue;
        app->control_open ^= k_bits[i];
        return true;
    }
    for (size_t i = 0; i < app->control_agents_len; i++) {
        if (!Clay_PointerOver(CLAY_IDI("ControlAgent", (uint32_t)i))) continue;
        snprintf(app->status_msg, sizeof(app->status_msg), "%s %s", fly_link_open(app->control_agents[i], false) ? "Opened" : "Could not open", app->control_agents[i]);
        return true;
    }
    for (size_t i = 0; i < app->control_skills_len; i++) {
        if (!Clay_PointerOver(CLAY_IDI("ControlSkill", (uint32_t)i))) continue;
        snprintf(app->status_msg, sizeof(app->status_msg), "%s %s", fly_link_open(app->control_skills[i].path, false) ? "Opened" : "Could not open", app->control_skills[i].path);
        return true;
    }
    for (size_t i = 0; i < app->control_templates_len; i++) {
        if (!Clay_PointerOver(CLAY_IDI("ControlTpl", (uint32_t)i))) continue;
        template_insert(app, app->control_templates[i].name, app->control_templates[i].body);
        return true;
    }
    for (int a = 0; a < CACT_COUNT; a++) {
        if (!Clay_PointerOver(CLAY_IDI("ControlAct", (uint32_t)a))) continue;
        app->control_key_cwd[0] = '\0'; /* counts may change (mode, trust, rules) */
        static const char *const k_cmd[CACT_COUNT] = { "/allow", "/guardrails", "/mcp", "/skills", "/config", "/mode", "/short-output", "/trust", "/cwd" };
        submit_prompt(app, k_cmd[a]);
        return true;
    }
    return Clay_PointerOver(CLAY_ID("ControlList"));
}

#define SESS_ROW_H 44.0f

typedef struct sess_sort_key {
    size_t      idx;
    uint64_t    ts;
    const char *id;
} sess_sort_key_t;

static int sess_sort_cmp(const void *a, const void *b) {
    const sess_sort_key_t *ka = (const sess_sort_key_t *)a;
    const sess_sort_key_t *kb = (const sess_sort_key_t *)b;
    if (ka->ts != kb->ts) return (kb->ts > ka->ts) ? 1 : -1;
    return strcmp(kb->id, ka->id);
}

/* Stable reverse-chronological order by creation time so sessions never jump when clicked, renamed, or edited. */
static size_t sessions_sorted_order(const gui_app_t *app, size_t *out, size_t cap) {
    size_t n = app->session_count < cap ? app->session_count : cap;
    if (n == 0) return 0;
    sess_sort_key_t keys[512];
    if (n > 512) n = 512;
    for (size_t i = 0; i < n; i++) {
        const fly_session_record_t *sr = &app->sessions[i];
        keys[i].idx = i;
        keys[i].ts = sr->created_at_ms > 0 ? sr->created_at_ms : sr->updated_at_ms;
        keys[i].id = sr->id;
    }
    qsort(keys, n, sizeof(keys[0]), sess_sort_cmp);
    for (size_t i = 0; i < n; i++) out[i] = keys[i].idx;
    return n;
}

static void format_session_short_meta(const gui_app_t *app, const fly_session_record_t *sr, char *out, size_t cap, bool remote) {
    if (!sr || cap == 0) { if (cap > 0) out[0] = '\0'; return; }
    uint64_t ts_ms = sr->created_at_ms > 0 ? sr->created_at_ms : sr->updated_at_ms;
    char when[32] = "";
    if (ts_ms > 0) {
        uint64_t now_ms = fly_now_ms();
        uint64_t age_s = (now_ms > ts_ms) ? (now_ms - ts_ms) / 1000u : 0;
        if (age_s < 60u) snprintf(when, sizeof(when), "now");
        else if (age_s < 3600u) snprintf(when, sizeof(when), "%llum ago", (unsigned long long)(age_s / 60u));
        else if (age_s < 86400u) snprintf(when, sizeof(when), "%lluh ago", (unsigned long long)(age_s / 3600u));
        else if (age_s < 172800u) snprintf(when, sizeof(when), "Yesterday");
        else {
            time_t sec = (time_t)(ts_ms / 1000u);
            struct tm ltm;
            localtime_r(&sec, &ltm);
            strftime(when, sizeof(when), "%b %d", &ltm);
        }
    }
    const char *cur_cwd = (app && remote) ? app->remote_state.cwd : ((app && app->rt) ? app->rt->cwd : "");
    bool diff_dir = sr->cwd[0] != '\0' && cur_cwd[0] != '\0' && strcmp(sr->cwd, cur_cwd) != 0;
    const char *ws_name = nullptr;
    if (app && sr->workspace_id[0]) {
        const fly_workspace_record_t *ws = remote ? app->remote_workspaces : app->workspaces;
        size_t wn = remote ? app->remote_ws_count : app->workspace_count;
        for (size_t i = 0; ws && i < wn; i++) {
            if (strcmp(ws[i].id, sr->workspace_id) == 0) {
                ws_name = ws[i].name;
                break;
            }
        }
    }
    if (ws_name && diff_dir) snprintf(out, cap, "%s · %s · %s", when, ws_name, path_basename_or_root(sr->cwd));
    else if (diff_dir) snprintf(out, cap, "%s · %s", when, path_basename_or_root(sr->cwd));
    else if (when[0]) snprintf(out, cap, "%s", when);
    else snprintf(out, cap, "%s", path_basename_or_root(sr->cwd));
}

#define SESS_HDR_H 24.0f
#define SESS_ITEM_CAP 640
enum { SESS_IT_HDR = 0, SESS_IT_LOCAL, SESS_IT_REMOTE };

typedef struct sess_side_item {
    uint8_t  kind;
    uint8_t  host; /* remote index; 255 = Local header */
    uint16_t idx;
} sess_side_item_t;

static const char *remote_host_label(const fly_remote_server_t *rs) {
    if (!rs) return "";
    const char *h = rs->host[0] ? rs->host : rs->name;
    const char *at = strchr(h, '@');
    return (at && at[1]) ? at + 1 : h;
}

static size_t sessions_sidebar_items(const gui_app_t *app, sess_side_item_t *out, size_t cap) {
    if (!app || !out || cap == 0) return 0;
    size_t n = 0;
    bool grouped = app->rt && app->rt->remote_count > 0 && app->rt->remotes;
    size_t order[512];
    size_t ln = sessions_sorted_order(app, order, 512);
    if (grouped && n < cap) out[n++] = (sess_side_item_t){ .kind = SESS_IT_HDR, .host = 255 };
    for (size_t i = 0; i < ln && n < cap; i++) {
        out[n++] = (sess_side_item_t){ .kind = SESS_IT_LOCAL, .idx = (uint16_t)order[i] };
    }
    if (!grouped) return n;
    size_t rn = app->rt->remote_count < 16 ? app->rt->remote_count : 16;
    for (size_t ri = 0; ri < rn && n < cap; ri++) {
        out[n++] = (sess_side_item_t){ .kind = SESS_IT_HDR, .host = (uint8_t)ri };
        bool active = app->remote_conn && strcmp(app->remote_active_name, app->rt->remotes[ri].name) == 0;
        if (!active) continue;
        size_t sc = app->remote_session_count < 512 ? app->remote_session_count : 512;
        for (size_t si = 0; si < sc && n < cap; si++) {
            out[n++] = (sess_side_item_t){ .kind = SESS_IT_REMOTE, .host = (uint8_t)ri, .idx = (uint16_t)si };
        }
    }
    return n;
}

static float sess_item_h(const sess_side_item_t *it) {
    return (it && it->kind == SESS_IT_HDR) ? SESS_HDR_H : SESS_ROW_H;
}

static void emit_session_row(gui_app_t *app, const fly_session_record_t *sr, uint32_t row_id,
                             float row_w, bool active, bool remote) {
    const gui_theme_t *th = &app->th;
    const char *title = sr->name[0] ? sr->name : "Untitled session";
    char meta[160];
    format_session_short_meta(app, sr, meta, sizeof(meta), remote);
    CLAY({
        .id = CLAY_IDI("SessionRow", row_id),
        .layout = {
            .layoutDirection = CLAY_TOP_TO_BOTTOM,
            .sizing = { CLAY_SIZING_FIXED(row_w), CLAY_SIZING_FIXED(SESS_ROW_H) },
            .padding = { 8, 10, 5, 5 },
            .childGap = 2,
            .childAlignment = { .y = CLAY_ALIGN_Y_CENTER },
        },
        .backgroundColor = active ? th->card_hi : (Clay_Hovered() ? th->card : (Clay_Color){ 0, 0, 0, 0 }),
        .cornerRadius = CLAY_CORNER_RADIUS(7),
    }) {
        CLAY({
            .layout = {
                .layoutDirection = CLAY_LEFT_TO_RIGHT,
                .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) },
                .childGap = 6,
                .childAlignment = { .y = CLAY_ALIGN_Y_CENTER },
            },
        }) {
            CLAY_TEXT(fit_text(app, title, active ? FLY_FONT_UI_BOLD : FLY_FONT_UI, 13,
                               row_w - (sr->parent_session_id[0] ? 54.0f : (active ? 30.0f : 18.0f)), false),
                      CLAY_TEXT_CONFIG({ .fontId = active ? FLY_FONT_UI_BOLD : FLY_FONT_UI, .fontSize = 13,
                                         .wrapMode = CLAY_TEXT_WRAP_NONE, .textColor = th->text_hi }));
            CLAY({ .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(1) } } }) {}
            if (sr->parent_session_id[0] != '\0') {
                CLAY_TEXT(CLAY_STRING("fork"),
                          CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 10, .textColor = th->text_dim }));
            }
            if (active || (!remote && bg_find_slot_by_sid(app, sr->id) >= 0)) {
                bool bg_run = !remote && bg_find_slot_by_sid(app, sr->id) >= 0;
                CLAY({
                    .layout = { .sizing = { CLAY_SIZING_FIXED(6), CLAY_SIZING_FIXED(6) } },
                    .backgroundColor = bg_run ? th->amber : th->accent,
                    .cornerRadius = CLAY_CORNER_RADIUS(3),
                }) {}
            }
        }
        CLAY_TEXT(fit_text(app, meta, FLY_FONT_UI, 11, row_w - 18.0f, false),
                  CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI, .fontSize = 11,
                                     .wrapMode = CLAY_TEXT_WRAP_NONE, .textColor = th->text_dim }));
    }
}

static void emit_sessions_sidebar(gui_app_t *app, float w, float body_h) {
    const gui_theme_t *th = &app->th;
    const char *active_id = (app->rt != nullptr) ? app->rt->session.id : "";
    const char *active_ws = (app->rt != nullptr) ? app->rt->workspace.id : "";
    CLAY({
        .layout = {
            .layoutDirection = CLAY_TOP_TO_BOTTOM,
            .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) },
            .padding = { 0, 0, 2, 4 },
            .childGap = 2,
        },
        .border = { .color = th->border, .width = { 0, 0, 0, 1, 0 } },
    }) {
        CLAY({
            .layout = {
                .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(20) },
                .padding = { 8, 8, 0, 0 },
                .childAlignment = { .y = CLAY_ALIGN_Y_CENTER },
            },
        }) {
            CLAY_TEXT(CLAY_STRING("Workspaces"),
                      CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI_BOLD, .fontSize = 11, .textColor = th->text_dim }));
            CLAY({ .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(1) } } }) {}
            CLAY({
                .id = CLAY_ID("RemOpenCfg"),
                .layout = { .padding = { 4, 4, 1, 1 } },
                .backgroundColor = Clay_Hovered() ? th->card_hi : (Clay_Color){ 0, 0, 0, 0 },
                .cornerRadius = CLAY_CORNER_RADIUS(4),
            }) {
                CLAY_TEXT(str_arena_cstr(&app->sarena, app->remote_conn ? "Remote" : "+ SSH"),
                          CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 10, .textColor = app->remote_conn ? th->green : th->accent }));
            }
        }
        if (app->remote_conn != nullptr) {
            char rlbl[192];
            const char *rcwd = app->remote_state.cwd[0] ? app->remote_state.cwd : "~";
            snprintf(rlbl, sizeof(rlbl), "%s · %s", app->remote_active_name, rcwd);
            CLAY({
                .layout = {
                    .layoutDirection = CLAY_TOP_TO_BOTTOM,
                    .sizing = { CLAY_SIZING_FIXED(w), CLAY_SIZING_FIT(0) },
                    .padding = { 8, 8, 4, 4 },
                    .childGap = 4,
                },
                .backgroundColor = th->card,
                .cornerRadius = CLAY_CORNER_RADIUS(6),
            }) {
                CLAY({ .layout = { .layoutDirection = CLAY_LEFT_TO_RIGHT, .childGap = 6, .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } } }) {
                    CLAY({ .layout = { .sizing = { CLAY_SIZING_FIXED(6), CLAY_SIZING_FIXED(6) } }, .backgroundColor = th->green, .cornerRadius = CLAY_CORNER_RADIUS(3) }) {}
                    CLAY_TEXT(fit_text(app, rlbl, FLY_FONT_MONO, 10, w - 30.0f, false),
                              CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 10, .wrapMode = CLAY_TEXT_WRAP_NONE, .textColor = th->text_hi }));
                }
                CLAY({ .layout = { .layoutDirection = CLAY_LEFT_TO_RIGHT, .childGap = 6 } }) {
                    CLAY({
                        .id = CLAY_ID("RemBrowseBtn"),
                        .layout = { .padding = { 6, 6, 2, 2 } },
                        .backgroundColor = Clay_Hovered() ? th->card_hi : th->bg,
                        .cornerRadius = CLAY_CORNER_RADIUS(4),
                    }) { CLAY_TEXT(CLAY_STRING("Browse folder"), CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 10, .textColor = th->accent })); }
                    CLAY({
                        .id = CLAY_ID("RemDiscBtn"),
                        .layout = { .padding = { 6, 6, 2, 2 } },
                        .backgroundColor = Clay_Hovered() ? th->err_bg : th->bg,
                        .cornerRadius = CLAY_CORNER_RADIUS(4),
                    }) { CLAY_TEXT(CLAY_STRING("Disconnect"), CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 10, .textColor = th->red })); }
                }
            }
        }
        const fly_workspace_record_t *ws_items = app->remote_conn ? app->remote_workspaces : app->workspaces;
        size_t ws_total = app->remote_conn ? app->remote_ws_count : app->workspace_count;
        const char *ws_act_id = app->remote_conn ? app->remote_state.workspace_id : active_ws;
        if (ws_total == 0) {
            CLAY({ .layout = { .padding = { 8, 8, 2, 4 } } }) {
                CLAY_TEXT(str_arena_cstr(&app->sarena, app->remote_conn ? "No remote workspaces — Browse folder" : "None yet — /workspace add"),
                          CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI, .fontSize = 11, .textColor = th->text_dim }));
            }
        } else {
            CLAY({
                .id = CLAY_ID("WsList"),
                .layout = {
                    .layoutDirection = CLAY_TOP_TO_BOTTOM,
                    .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) },
                    .childGap = 1,
                },
            }) {
                for (size_t wi = 0; wi < ws_total; wi++) {
                    const fly_workspace_record_t *ws = &ws_items[wi];
                    bool wact = ws_act_id[0] != '\0' && strcmp(ws->id, ws_act_id) == 0;
                    CLAY({
                        .id = CLAY_IDI("WsRow", (uint32_t)wi),
                        .layout = {
                            .layoutDirection = CLAY_LEFT_TO_RIGHT,
                            .sizing = { CLAY_SIZING_FIXED(w), CLAY_SIZING_FIXED(26) },
                            .padding = { 8, 10, 0, 0 },
                            .childGap = 6,
                            .childAlignment = { .y = CLAY_ALIGN_Y_CENTER },
                        },
                        .backgroundColor = wact ? th->card_hi : (Clay_Hovered() ? th->card : (Clay_Color){ 0, 0, 0, 0 }),
                        .cornerRadius = CLAY_CORNER_RADIUS(6),
                    }) {
                        emit_ui_icon(app, FLY_ICON_FOLDER, 12.0f, wact ? th->accent : th->text_dim);
                        CLAY_TEXT(fit_text(app, ws->name, wact ? FLY_FONT_UI_BOLD : FLY_FONT_UI, 12, w - 36.0f, false),
                                  CLAY_TEXT_CONFIG({ .fontId = wact ? FLY_FONT_UI_BOLD : FLY_FONT_UI, .fontSize = 12,
                                                     .wrapMode = CLAY_TEXT_WRAP_NONE, .textColor = wact ? th->text_hi : th->text_dim }));
                    }
                }
            }
        }
    }
    sess_side_item_t items[SESS_ITEM_CAP];
    size_t total = sessions_sidebar_items(app, items, SESS_ITEM_CAP);
    size_t s_cnt = 0;
    for (size_t i = 0; i < total; i++) if (items[i].kind != SESS_IT_HDR) s_cnt++;
    bool grouped = app->rt && app->rt->remote_count > 0;
    CLAY({
        .layout = {
            .layoutDirection = CLAY_LEFT_TO_RIGHT,
            .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(26) },
            .padding = { 8, 4, 0, 0 },
            .childAlignment = { .y = CLAY_ALIGN_Y_CENTER },
        },
    }) {
        char cbuf[48];
        snprintf(cbuf, sizeof(cbuf), "Sessions (%zu)", s_cnt);
        CLAY_TEXT(str_arena_cstr(&app->sarena, cbuf),
                  CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI_BOLD, .fontSize = 11, .textColor = th->text_dim }));
        CLAY({ .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(1) } } }) {}
        CLAY({
            .id = CLAY_ID("NewSessionBtn"),
            .layout = { .padding = { 6, 6, 3, 3 } },
            .backgroundColor = Clay_Hovered() ? th->card_hi : (Clay_Color){ 0, 0, 0, 0 },
            .cornerRadius = CLAY_CORNER_RADIUS(5),
        }) {
            emit_ui_icon(app, FLY_ICON_PLUS, 12.0f, Clay_Hovered() ? th->text_hi : th->text_dim);
        }
    }
    if (s_cnt == 0 && !grouped) {
        app->sessions_first = app->sessions_end = 0;
        CLAY({ .layout = { .layoutDirection = CLAY_TOP_TO_BOTTOM, .padding = { 8, 8, 6, 4 } } }) {
            const char *hint = "No saved sessions yet. Click + New session to start one.";
            emit_wrapped_text(app, hint, strlen(hint), FLY_FONT_UI, 12, w - 16.0f, th->text_dim);
        }
        return;
    }
    Clay_ScrollContainerData sc = Clay_GetScrollContainerData(CLAY_ID("SessionsList"));
    float top = sc.found && sc.scrollPosition ? fmaxf(0.0f, -sc.scrollPosition->y) : 0.0f;
    float view_h = body_h;
    float y = 0.0f, before = 0.0f, after = 0.0f;
    size_t first = total, end = total;
    for (size_t i = 0; i < total; i++) {
        float h = sess_item_h(&items[i]);
        if (y + h > top && first == total) first = i;
        if (y < top + view_h + SESS_ROW_H) end = i + 1;
        y += h;
    }
    if (first > end) first = end;
    for (size_t i = 0; i < first; i++) before += sess_item_h(&items[i]);
    for (size_t i = end; i < total; i++) after += sess_item_h(&items[i]);
    app->sessions_first = first;
    app->sessions_end = end;
    CLAY({
        .id = CLAY_ID("SessionsList"),
        .layout = { .layoutDirection = CLAY_TOP_TO_BOTTOM, .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_GROW(0) }, .padding = { .right = 10 } },
        .clip = { .vertical = true, .childOffset = Clay_GetScrollOffset() },
    }) {
        if (before > 0.0f) CLAY({ .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(before) } } }) {}
        float row_w = fmaxf(0.0f, w - 10.0f);
        if (s_cnt == 0 && grouped) {
            CLAY({ .layout = { .layoutDirection = CLAY_TOP_TO_BOTTOM, .padding = { 8, 8, 6, 4 } } }) {
                const char *hint = "No saved sessions yet. Click + New session to start one.";
                emit_wrapped_text(app, hint, strlen(hint), FLY_FONT_UI, 12, w - 16.0f, th->text_dim);
            }
        }
        for (size_t i = first; i < end; i++) {
            const sess_side_item_t *it = &items[i];
            if (it->kind == SESS_IT_HDR) {
                bool local_hdr = it->host == 255;
                bool host_on = !local_hdr && app->remote_conn && app->rt &&
                               it->host < app->rt->remote_count &&
                               strcmp(app->remote_active_name, app->rt->remotes[it->host].name) == 0;
                const char *label = local_hdr ? "Local" : remote_host_label(&app->rt->remotes[it->host]);
                CLAY({
                    .id = CLAY_IDI("SessHostHdr", local_hdr ? 0 : (uint32_t)it->host + 1u),
                    .layout = {
                        .layoutDirection = CLAY_LEFT_TO_RIGHT,
                        .sizing = { CLAY_SIZING_FIXED(row_w), CLAY_SIZING_FIXED(SESS_HDR_H) },
                        .padding = { 8, 8, 0, 0 },
                        .childGap = 6,
                        .childAlignment = { .y = CLAY_ALIGN_Y_CENTER },
                    },
                    .backgroundColor = (!local_hdr && Clay_Hovered()) ? th->card : (Clay_Color){ 0, 0, 0, 0 },
                    .cornerRadius = CLAY_CORNER_RADIUS(5),
                }) {
                    CLAY({
                        .layout = { .sizing = { CLAY_SIZING_FIXED(6), CLAY_SIZING_FIXED(6) } },
                        .backgroundColor = host_on ? th->green : th->text_dim,
                        .cornerRadius = CLAY_CORNER_RADIUS(3),
                    }) {}
                    CLAY_TEXT(fit_text(app, label, FLY_FONT_UI_BOLD, 11, row_w - 28.0f, false),
                              CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI_BOLD, .fontSize = 11,
                                                 .wrapMode = CLAY_TEXT_WRAP_NONE,
                                                 .textColor = host_on ? th->text_hi : th->text_dim }));
                }
                continue;
            }
            const fly_session_record_t *sr = (it->kind == SESS_IT_REMOTE) ? &app->remote_sessions[it->idx] : &app->sessions[it->idx];
            bool remote = it->kind == SESS_IT_REMOTE;
            const char *act = remote ? app->remote_state.session_id : active_id;
            bool active = act[0] != '\0' && strcmp(sr->id, act) == 0 && (remote ? app->remote_conn != nullptr : app->remote_conn == nullptr);
            emit_session_row(app, sr, (uint32_t)i, row_w, active, remote);
        }
        if (after > 0.0f) CLAY({ .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(after) } } }) {}
    }
}

static bool sessions_sidebar_click(gui_app_t *app) {
    if (!app->show_sidebar || app->sidebar_tab != 2) return false;
    if (Clay_PointerOver(CLAY_ID("NewSessionBtn"))) {
        if (app->remote_conn != nullptr) start_remote_op(app, 5, nullptr, nullptr, false);
        else submit_prompt(app, "/new");
        return true;
    }
    if (Clay_PointerOver(CLAY_ID("RemOpenCfg"))) {
        app->show_drawer = true;
        app->drawer_mode = 3;
        app->cfg_tab = 4;
        app->focus = FOCUS_CFG_REM_NAME;
        input_sel_clear(app);
        return true;
    }
    if (app->remote_conn != nullptr) {
        if (Clay_PointerOver(CLAY_ID("RemBrowseBtn"))) {
            app->show_remote_dirs = true;
            app->remote_dirs_err[0] = '\0';
            start_remote_op(app, 4, nullptr, app->remote_state.cwd, app->remote_dirs_hidden);
            return true;
        }
        if (Clay_PointerOver(CLAY_ID("RemDiscBtn"))) {
            remote_disconnect_active(app);
            snprintf(app->status_msg, sizeof(app->status_msg), "Disconnected from remote server");
            return true;
        }
    }
    const fly_workspace_record_t *ws_items = app->remote_conn ? app->remote_workspaces : app->workspaces;
    size_t ws_total = app->remote_conn ? app->remote_ws_count : app->workspace_count;
    if (ws_total > 0 && Clay_PointerOver(CLAY_ID("WsList"))) {
        for (size_t wi = 0; wi < ws_total; wi++) {
            if (!Clay_PointerOver(CLAY_IDI("WsRow", (uint32_t)wi))) continue;
            if (app->remote_conn != nullptr) {
                start_remote_op(app, 2, nullptr, ws_items[wi].id, false);
            } else {
                char cmd[160];
                snprintf(cmd, sizeof(cmd), "/workspace open %s", ws_items[wi].name);
                submit_prompt(app, cmd);
            }
            app->show_favorites = false;
            app->drawer_max = false;
            return true;
        }
        return true;
    }
    if (!Clay_PointerOver(CLAY_ID("SessionsList"))) return false;
    sess_side_item_t items[SESS_ITEM_CAP];
    size_t total = sessions_sidebar_items(app, items, SESS_ITEM_CAP);
    for (size_t i = app->sessions_first; i < app->sessions_end && i < total; i++) {
        const sess_side_item_t *it = &items[i];
        if (it->kind == SESS_IT_HDR) {
            if (it->host == 255 || !app->rt || it->host >= app->rt->remote_count) continue;
            if (!Clay_PointerOver(CLAY_IDI("SessHostHdr", (uint32_t)it->host + 1u))) continue;
            bool active = app->remote_conn && strcmp(app->remote_active_name, app->rt->remotes[it->host].name) == 0;
            if (!active) start_remote_op(app, 1, &app->rt->remotes[it->host], nullptr, false);
            return true;
        }
        if (!Clay_PointerOver(CLAY_IDI("SessionRow", (uint32_t)i))) continue;
        if (it->kind == SESS_IT_REMOTE) {
            start_remote_op(app, 6, nullptr, app->remote_sessions[it->idx].id, false);
        } else {
            if (app->remote_conn) remote_disconnect_active(app);
            open_session_in_ui(app, app->sessions[it->idx].id);
        }
        app->show_favorites = false;
        app->drawer_max = false;
        return true;
    }
    return true;
}

static void emit_outline(gui_app_t *app, float body_h) {
    const gui_theme_t *th = &app->th;
    const fly_block_stream_t *bs = outline_blocks(app);
    outline_build(app);
    float eff_sw = app->sidebar_w;
    gui_effective_panel_widths(app, &eff_sw, nullptr, nullptr);
    float w = eff_sw - 12.0f;
    CLAY({
        .id = CLAY_ID("Sidebar"),
        .layout = {
            .layoutDirection = CLAY_TOP_TO_BOTTOM,
            .sizing = { CLAY_SIZING_FIXED(eff_sw), CLAY_SIZING_FIXED(body_h) },
            .padding = { 6, 6, 4, 4 },
            .childGap = 4,
        },
        .backgroundColor = th->sidebar_bg,
        .border = { .color = th->border, .width = { 0, 1, 0, 0, 0 } },
    }) {
        {
            bool has_ws = (app->rt && app->rt->workspace.id[0] != '\0');
            const char *src_path = has_ws ? app->rt->workspace.root_path : (app->rt && app->rt->cwd[0] ? app->rt->cwd : "/");
            char title_buf[256];
            const char *ws_title = has_ws ? app->rt->workspace.name : path_basename_or_root(src_path);
            snprintf(title_buf, sizeof(title_buf), "%s", ws_title);
            /* Strip trailing slash from folder name copied into title_buf. */
            if (!has_ws && strlen(title_buf) > 1) {
                size_t tl = strlen(title_buf);
                while (tl > 1 && title_buf[tl - 1] == '/') title_buf[--tl] = '\0';
            }
            ws_title = title_buf;
            char pbuf[256];
            const char *home = getenv("HOME");
            size_t hlen = home ? strlen(home) : 0;
            if (hlen > 0 && strncmp(src_path, home, hlen) == 0 && (src_path[hlen] == '/' || src_path[hlen] == '\0')) {
                snprintf(pbuf, sizeof(pbuf), "~%s", src_path[hlen] ? src_path + hlen : "");
            } else {
                snprintf(pbuf, sizeof(pbuf), "%s", src_path);
            }
            size_t max_chars = w > 120.0f ? (size_t)((w - 28.0f) / 6.8f) : 18u;
            if (max_chars < 14u) max_chars = 14u;
            size_t plen = strlen(pbuf);
            if (plen > max_chars) {
                size_t start = plen - (max_chars - 3u);
                while (start < plen && ((unsigned char)pbuf[start] & 0xC0) == 0x80) start++;
                char trimmed[256];
                snprintf(trimmed, sizeof(trimmed), "...%s", pbuf + start);
                snprintf(pbuf, sizeof(pbuf), "%s", trimmed);
            }
            CLAY({
                .id = CLAY_ID("SidebarWorkspace"),
                .layout = {
                    .layoutDirection = CLAY_TOP_TO_BOTTOM,
                    .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) },
                    .padding = { 8, 8, 6, 6 },
                    .childGap = 2,
                },
                .backgroundColor = Clay_Hovered() ? th->card_hi : (Clay_Color){ 0, 0, 0, 0 },
                .cornerRadius = CLAY_CORNER_RADIUS(6),
                .border = { .color = th->border, .width = { 0, 0, 0, 1, 0 } },
            }) {
                CLAY({
                    .layout = {
                        .layoutDirection = CLAY_LEFT_TO_RIGHT,
                        .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) },
                        .childGap = 6,
                        .childAlignment = { .y = CLAY_ALIGN_Y_CENTER },
                    },
                }) {
                    emit_ui_icon(app, FLY_ICON_FOLDER, 12.0f, has_ws ? th->accent : th->text_dim);
                    CLAY_TEXT(str_arena_cstr(&app->sarena, ws_title),
                              CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI_BOLD, .fontSize = 12, .textColor = has_ws ? th->accent : th->text_hi, .wrapMode = CLAY_TEXT_WRAP_NONE }));
                }
                CLAY_TEXT(str_arena_cstr(&app->sarena, pbuf),
                          CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 11, .textColor = th->text_dim, .wrapMode = CLAY_TEXT_WRAP_NONE }));
            }
        }
        CLAY({
            .layout = {
                .layoutDirection = CLAY_LEFT_TO_RIGHT,
                .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(26) },
                .padding = { 4, 2, 0, 0 },
                .childAlignment = { .y = CLAY_ALIGN_Y_CENTER },
            },
        }) {
            CLAY({
                .id = CLAY_ID("SidebarTabOutline"),
                .layout = { .padding = { 7, 7, 4, 4 } },
                .backgroundColor = app->sidebar_tab == 0 ? th->accent_bg : (Clay_Hovered() ? th->card_hi : (Clay_Color){ 0, 0, 0, 0 }),
                .cornerRadius = CLAY_CORNER_RADIUS(5),
            }) {
                CLAY_TEXT(CLAY_STRING("Outline"), CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI_BOLD, .fontSize = 12, .textColor = app->sidebar_tab == 0 ? th->text_hi : th->text_dim }));
            }
            CLAY({ .layout = { .sizing = { CLAY_SIZING_FIXED(2), CLAY_SIZING_FIXED(1) } } }) {}
            CLAY({
                .id = CLAY_ID("SidebarTabControl"),
                .layout = { .padding = { 7, 7, 4, 4 } },
                .backgroundColor = app->sidebar_tab == 1 ? th->accent_bg : (Clay_Hovered() ? th->card_hi : (Clay_Color){ 0, 0, 0, 0 }),
                .cornerRadius = CLAY_CORNER_RADIUS(5),
            }) {
                CLAY_TEXT(CLAY_STRING("Control"), CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI_BOLD, .fontSize = 12, .textColor = app->sidebar_tab == 1 ? th->text_hi : th->text_dim }));
            }
            CLAY({ .layout = { .sizing = { CLAY_SIZING_FIXED(2), CLAY_SIZING_FIXED(1) } } }) {}
            CLAY({
                .id = CLAY_ID("SidebarTabSessions"),
                .layout = { .padding = { 7, 7, 4, 4 } },
                .backgroundColor = app->sidebar_tab == 2 ? th->accent_bg : (Clay_Hovered() ? th->card_hi : (Clay_Color){ 0, 0, 0, 0 }),
                .cornerRadius = CLAY_CORNER_RADIUS(5),
            }) {
                CLAY_TEXT(CLAY_STRING("Sessions"), CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI_BOLD, .fontSize = 12, .textColor = app->sidebar_tab == 2 ? th->text_hi : th->text_dim }));
            }
            CLAY({ .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(1) } } }) {}
            if (app->sidebar_tab == 0) {
                CLAY({
                    .id = CLAY_ID("NewSessionBtn"),
                    .layout = { .padding = { 6, 6, 3, 3 } },
                    .backgroundColor = Clay_Hovered() ? th->accent_bg : (Clay_Color){ 0, 0, 0, 0 },
                    .cornerRadius = CLAY_CORNER_RADIUS(5),
                }) {
                    CLAY_TEXT(CLAY_STRING("+"), CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI_BOLD, .fontSize = 13, .textColor = th->accent }));
                }
            }
        }
        if (app->sidebar_tab == 1) {
            emit_control(app, w);
        } else if (app->sidebar_tab == 2) {
            emit_sessions_sidebar(app, w, body_h);
        } else {
        if (app->outline_len == 0) {
            CLAY({ .layout = { .layoutDirection = CLAY_TOP_TO_BOTTOM, .padding = { 8, 8, 4, 4 } } }) {
                const char *hint = "Your prompts appear here, with the files each one changed and any errors. Click one to jump to it.";
                emit_wrapped_text(app, hint, strlen(hint), FLY_FONT_UI, 12, w - 16.0f, th->text_dim);
            }
        }
        /* Only rows on screen are laid out; the rest are one spacer above and one below. */
        Clay_ScrollContainerData sc = Clay_GetScrollContainerData(CLAY_ID("OutlineList"));
        float top = sc.found && sc.scrollPosition ? fmaxf(0.0f, -sc.scrollPosition->y) : 0.0f;
        size_t first = (size_t)(top / OUTLINE_ROW_H), end = first + (size_t)(body_h / OUTLINE_ROW_H) + 2;
        if (end > app->outline_len) end = app->outline_len;
        if (first > end) first = end;
        app->outline_first = first;
        app->outline_end = end;
        CLAY({
            .id = CLAY_ID("OutlineList"),
            .layout = { .layoutDirection = CLAY_TOP_TO_BOTTOM, .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_GROW(0) } },
            .clip = { .vertical = true, .childOffset = Clay_GetScrollOffset() },
        }) {
            if (first > 0) CLAY({ .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED((float)first * OUTLINE_ROW_H) } } }) {}
            for (size_t i = first; i < end; i++) {
                outline_kind_t kind = app->outline[i].kind;
                const fly_ui_block_t *b = &bs->items[app->outline[i].block];
                bool prompt = kind == OUTLINE_PROMPT, on = b->id == app->selected_block_id;
                uint16_t font = kind == OUTLINE_FILE ? FLY_FONT_MONO : FLY_FONT_UI, size = prompt ? 13 : 12, pad = prompt ? 8 : 20;
                char label[640];
                outline_label(app, b, kind, label, sizeof(label));
                CLAY({
                    .id = CLAY_IDI("OutlineRow", (uint32_t)i),
                    .layout = {
                        .sizing = { CLAY_SIZING_FIXED(w), CLAY_SIZING_FIXED(OUTLINE_ROW_H) },
                        .padding = { pad, 12, 0, 0 },
                        .childAlignment = { .y = CLAY_ALIGN_Y_CENTER },
                    },
                    .backgroundColor = on ? th->accent_bg : (Clay_Hovered() ? th->card_hi : (Clay_Color){ 0, 0, 0, 0 }),
                    .cornerRadius = CLAY_CORNER_RADIUS(5),
                }) {
                    CLAY_TEXT(fit_text(app, label, font, size, w - (float)pad - 12.0f, kind == OUTLINE_FILE),
                              CLAY_TEXT_CONFIG({ .fontId = font, .fontSize = size, .wrapMode = CLAY_TEXT_WRAP_NONE,
                                                 .textColor = prompt ? th->text_hi : (kind == OUTLINE_ERROR ? th->red : th->text_dim) }));
                }
            }
            if (end < app->outline_len) CLAY({ .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED((float)(app->outline_len - end) * OUTLINE_ROW_H) } } }) {}
        }
        }
    }
}

static void outline_jump(gui_app_t *app, size_t i) {
    if (i >= app->outline_len) return;
    if (app->grid_2x2) {
        if (app->qworkers[app->grid_active].running) {
            snprintf(app->status_msg, sizeof(app->status_msg), "Pane %d is still working. Jump once it finishes", app->grid_active + 1);
            return;
        }
        app->grid_2x2 = false; /* panes hold only the latest messages, the single view has them all */
        snprintf(app->status_msg, sizeof(app->status_msg), "Maximized pane %d (" FLY_MOD_LABEL "+Shift+Enter for all panes)", app->grid_active + 1);
    }
    fly_ui_block_t *b = &app->blocks.items[app->outline[i].block];
    if (app->outline[i].kind != OUTLINE_PROMPT) b->collapsed = false;
    app->selected_block_id = b->id;
    app->scroll_to_block_id = b->id;
    app->auto_scroll = false;
    app->show_favorites = false;
    app->drawer_max = false;
}

static bool outline_click(gui_app_t *app) {
    if (!app->show_sidebar || !Clay_PointerOver(CLAY_ID("OutlineList"))) return false;
    for (size_t i = app->outline_first; i < app->outline_end; i++) {
        if (!Clay_PointerOver(CLAY_IDI("OutlineRow", (uint32_t)i))) continue;
        outline_build(app); /* messages may have arrived since the last frame */
        outline_jump(app, i);
        break;
    }
    return true;
}

static Clay_RenderCommandArray build_ui(gui_app_t *app) {
    g_ui_icon_tag_count = 0;
    str_arena_reset(&app->sarena);
    g_blk_viz_tag_count = 0;
    app->sel_line_count = 0;
    app->link_hit_count = 0;
    if (!app->is_streaming) { /* the worker owns the messages while it runs */
        const fly_agent_t *ag = &app->rt->agent;
        if (ag->messages_len != app->ctx_msgs_len || (const void *)ag->messages != app->ctx_msgs) { /* reads every message */
            app->ctx_tokens = fly_runtime_estimate_context_tokens(app->rt);
            app->ctx_msgs_len = ag->messages_len;
            app->ctx_msgs = ag->messages;
        }
        if (app->show_drawer && app->drawer_mode == 5) fly_runtime_context_stats(app->rt, &app->ctx_stats);
    }

    app->th = gui_theme_for(app->style_vibe == 1, app->theme_is_light);
    const Clay_Color bg = app->th.bg, card = app->th.card, card_hi = app->th.card_hi;
    const Clay_Color err_bg = app->th.err_bg, border = app->th.border;
    const Clay_Color accent = app->th.accent, accent_bg = app->th.accent_bg, green = app->th.green, amber = app->th.amber, red = app->th.red;
    const Clay_Color text_hi = app->th.text_hi, text_dim = app->th.text_dim;

    float sidebar_w = 0.0f, drawer_w = 0.0f, pane_w = 0.0f;
    gui_effective_panel_widths(app, &sidebar_w, &drawer_w, &pane_w);
    float side_pad  = 6.0f;
    float stream_inner_w = fmaxf(160.0f, pane_w - side_pad * 2.0f - 20.0f);

    char model_pill[320];
    snprintf(model_pill, sizeof(model_pill), "%s / %s", app->rt->provider_buf, app->rt->model_buf);
    snprintf(app->thinking_label, sizeof(app->thinking_label), "thinking: %s", thinking_name(app->rt->agent.config.thinking_level));

    char title_buf[160];
    if (app->rt->session.name[0]) snprintf(title_buf, sizeof(title_buf), "%s", app->rt->session.name);
    else snprintf(title_buf, sizeof(title_buf), "Untitled session");

    float composer_h = 36.0f;
    bool composer_multiline = false;
    if (app->input_len > 0 || app->ime_preedit[0] != '\0') {
        fly_wrapped_line_t *cw = nullptr;
        size_t cn = 0;
        float cmax_w = composer_wrap_width(app);
        fly_text_wrap(&app->te, app->input_buf, app->input_len, FLY_FONT_MONO, 14, cmax_w, &cw, &cn);
        const fly_shaped_line_t *m = fly_text_shape(&app->te, "Ag", 2, FLY_FONT_MONO, 14);
        float lh = m->line_height;
        if (cn > 1) {
            composer_multiline = true;
            composer_h = fminf(140.0f, 14.0f + (float)cn * lh);
        }
        size_t caret_row = 0;
        for (size_t i = 0; i < cn; i++) {
            if (app->input_caret >= cw[i].start && app->input_caret <= cw[i].end) { caret_row = i; break; }
            if (app->input_caret > cw[i].end) caret_row = i;
        }
        free(cw);
        float inner_h = fmaxf(lh, composer_h - 14.0f);
        float ctop = (float)caret_row * lh;
        float cbot = ctop + lh;
        if (ctop < app->composer_scroll_y) app->composer_scroll_y = ctop;
        if (cbot > app->composer_scroll_y + inner_h) app->composer_scroll_y = cbot - inner_h;
        float max_cs = fmaxf(0.0f, (float)cn * lh - inner_h);
        if (app->composer_scroll_y > max_cs) app->composer_scroll_y = max_cs;
        if (app->composer_scroll_y < 0.0f) app->composer_scroll_y = 0.0f;
    } else {
        app->composer_scroll_y = 0.0f;
    }
    float composer_row_h = composer_h + 34.0f;
    float body_h = fmaxf(200.0f, (float)app->win_h - 46.0f - 24.0f);
    float stream_h = fmaxf(100.0f, body_h - PANE_GAP * 3.0f - composer_row_h);

    Clay_BeginLayout();

    CLAY({
        .id = CLAY_ID("Root"),
        .layout = {
            .layoutDirection = CLAY_TOP_TO_BOTTOM,
            .sizing = { CLAY_SIZING_FIXED((float)app->win_w), CLAY_SIZING_FIXED((float)app->win_h) },
        },
        .backgroundColor = bg,
    }) {
        /* --- Top Bar --- */
        CLAY({
            .id = CLAY_ID("TopBar"),
            .layout = {
                .layoutDirection = CLAY_LEFT_TO_RIGHT,
                .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(46) },
                .padding = { 12, 12, 4, 4 },
                .childGap = 8,
                .childAlignment = { .y = CLAY_ALIGN_Y_CENTER },
            },
            .backgroundColor = bg,
            .border = { .color = border, .width = { 0, 0, 0, 1, 0 } },
        }) {
            CLAY({
                .id = CLAY_ID("SidebarToggle"),
                .layout = { .padding = { 7, 7, 6, 6 }, .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } },
                .backgroundColor = Clay_Hovered() ? card_hi : (Clay_Color){ 0, 0, 0, 0 },
                .cornerRadius = CLAY_CORNER_RADIUS(6),
            }) {
                emit_ui_icon(app, FLY_ICON_SIDEBAR, 14.0f, text_dim);
            }
            {
                char top_sub[160] = "";
                const char *ws_or_dir = (app->rt && app->rt->workspace.id[0])
                    ? app->rt->workspace.name
                    : path_basename_or_root((app->rt && app->rt->cwd[0]) ? app->rt->cwd : "/");
                bool dirty_git = app->git_changes.is_repo &&
                                 (app->git_changes.unstaged_len > 0 || app->git_changes.staged_len > 0 || app->git_changes.untracked_count > 0);
                if (app->git_changes.is_repo && app->git_changes.branch[0]) {
                    snprintf(top_sub, sizeof(top_sub), "%s · %s%s", ws_or_dir, app->git_changes.branch,
                             dirty_git ? " · uncommitted changes" : "");
                } else {
                    snprintf(top_sub, sizeof(top_sub), "%s", ws_or_dir);
                }
                CLAY({
                    .layout = {
                        .layoutDirection = CLAY_TOP_TO_BOTTOM,
                        .sizing = { CLAY_SIZING_FIT(0), CLAY_SIZING_FIT(0) },
                        .childGap = 1,
                    },
                }) {
                    CLAY({
                        .layout = {
                            .layoutDirection = CLAY_LEFT_TO_RIGHT,
                            .childGap = 2,
                            .childAlignment = { .y = CLAY_ALIGN_Y_CENTER },
                        },
                    }) {
                        CLAY({
                            .id = CLAY_ID("SessionTitleBtn"),
                            .layout = { .padding = { 4, 4, 1, 1 }, .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } },
                            .backgroundColor = Clay_Hovered() ? card : (Clay_Color){ 0, 0, 0, 0 },
                            .cornerRadius = CLAY_CORNER_RADIUS(5),
                        }) {
                            CLAY_TEXT(str_arena_cstr(&app->sarena, title_buf),
                                      CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI_BOLD, .fontSize = 15, .textColor = text_hi }));
                        }
                        CLAY({
                            .id = CLAY_ID("SessionSearchBtn"),
                            .layout = { .padding = { 5, 5, 4, 4 }, .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } },
                            .backgroundColor = Clay_Hovered() ? card : (Clay_Color){ 0, 0, 0, 0 },
                            .cornerRadius = CLAY_CORNER_RADIUS(5),
                        }) {
                            emit_ui_icon(app, FLY_ICON_SEARCH, 13.0f, Clay_Hovered() ? text_hi : text_dim);
                        }
                    }
                    CLAY({ .layout = { .padding = { 4, 0, 0, 0 } } }) {
                        CLAY_TEXT(str_arena_cstr(&app->sarena, top_sub),
                                  CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI, .fontSize = 11, .textColor = dirty_git ? amber : text_dim }));
                    }
                }
            }

            CLAY({ .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(1) } } }) {}

            {
                bool chg_on = app->show_drawer && app->drawer_mode == 2;
                CLAY({
                    .id = CLAY_ID("ChangesBtn"),
                    .layout = { .padding = { 10, 10, 6, 6 }, .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } },
                    .backgroundColor = chg_on ? accent_bg : (Clay_Hovered() ? card_hi : (Clay_Color){ 0, 0, 0, 0 }),
                    .cornerRadius = CLAY_CORNER_RADIUS(6),
                }) {
                    CLAY_TEXT(CLAY_STRING("Changes"),
                              CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI, .fontSize = 13, .textColor = chg_on ? accent : text_dim }));
                }
            }
            CLAY({
                .id = CLAY_ID("GridToggle"),
                .layout = { .padding = { 10, 10, 6, 6 }, .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } },
                .backgroundColor = app->grid_2x2 ? accent_bg : (Clay_Hovered() ? card_hi : (Clay_Color){ 0, 0, 0, 0 }),
                .cornerRadius = CLAY_CORNER_RADIUS(6),
            }) {
                CLAY_TEXT(CLAY_STRING("Split"),
                          CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI, .fontSize = 13, .textColor = app->grid_2x2 ? accent : text_dim }));
            }
            CLAY({
                .id = CLAY_ID("MoreBtn"),
                .layout = { .padding = { 8, 8, 7, 7 }, .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } },
                .backgroundColor = app->show_more ? accent_bg : (Clay_Hovered() ? card_hi : (Clay_Color){ 0, 0, 0, 0 }),
                .cornerRadius = CLAY_CORNER_RADIUS(6),
            }) {
                emit_ui_icon(app, FLY_ICON_MORE, 16.0f, app->show_more ? accent : text_dim);
            }
        }

        /* --- Main Body (Sidebar + Stream/Composer) --- */
        CLAY({
            .id = CLAY_ID("Body"),
            .layout = {
                .layoutDirection = CLAY_LEFT_TO_RIGHT,
                .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(body_h) },
            },
            .clip = { .vertical = true },
        }) {
            /* Sidebar */
            if (app->show_sidebar) emit_outline(app, body_h);
            else app->outline_seen = 0; /* start at the newest prompt when it opens again */

            /* Right Pane: Stream + Composer (hidden while right drawer is maximized) */
            if (!(app->show_drawer && app->drawer_max)) CLAY({
                .id = CLAY_ID("MainPane"),
                .layout = {
                    .layoutDirection = CLAY_TOP_TO_BOTTOM,
                    .sizing = { CLAY_SIZING_FIXED(pane_w), CLAY_SIZING_FIXED(body_h) },
                    .padding = { (uint16_t)side_pad, (uint16_t)side_pad, (uint16_t)PANE_GAP, (uint16_t)PANE_GAP },
                    .childGap = (uint16_t)PANE_GAP,
                },
                .clip = { .horizontal = true, .vertical = true },
            }) {
                /* Scrollable Stream Container (or 2x2 multi-session matrix). */
                if (app->grid_2x2 && !app->show_favorites) {
                    float grid_w = pane_w - side_pad * 2.0f - PANE_GAP, grid_h = stream_h - PANE_GAP;
                    float col_w[2] = { floorf(grid_w * app->split_x), 0.0f }, row_h[2] = { floorf(grid_h * app->split_y), 0.0f };
                    col_w[1] = grid_w - col_w[0];
                    row_h[1] = grid_h - row_h[0];
                    CLAY({
                        .layout = {
                            .layoutDirection = CLAY_TOP_TO_BOTTOM,
                            .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(stream_h) },
                            .childGap = (uint16_t)PANE_GAP,
                        },
                    }) {
                        for (int gr = 0; gr < 2; gr++) {
                            CLAY({
                                .layout = {
                                    .layoutDirection = CLAY_LEFT_TO_RIGHT,
                                    .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(row_h[gr]) },
                                    .childGap = (uint16_t)PANE_GAP,
                                },
                            }) {
                                for (int gc = 0; gc < 2; gc++) {
                                    int s = gr * 2 + gc;
                                    bool act = (s == app->grid_active);
                                    char qlbl[160];
                                    (void)grid_session_label(app, app->grid_sids[s], qlbl, sizeof(qlbl));
                                    char snum[4];
                                    snprintf(snum, sizeof(snum), "%d", s + 1);
                                    const fly_block_stream_t *bl = (app->qworkers[s].running || !act) ? &app->grid_blocks[s] : &app->blocks;
                                    CLAY({
                                        .id = CLAY_IDI("GridPane", (uint32_t)s),
                                        .layout = {
                                            .layoutDirection = CLAY_TOP_TO_BOTTOM,
                                            .sizing = { CLAY_SIZING_FIXED(col_w[gc]), CLAY_SIZING_FIXED(row_h[gr]) },
                                            .padding = { 8, 8, 6, 6 },
                                            .childGap = 4,
                                        },
                                        .backgroundColor = card,
                                        .cornerRadius = CLAY_CORNER_RADIUS(10),
                                        .border = { .color = act ? accent : border, .width = { act ? 2 : 1, act ? 2 : 1, act ? 2 : 1, act ? 2 : 1, 0 } },
                                        .clip = { .horizontal = true },
                                    }) {
                                        CLAY({
                                            .layout = {
                                                .layoutDirection = CLAY_LEFT_TO_RIGHT,
                                                .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) },
                                                .childGap = 6,
                                                .childAlignment = { .y = CLAY_ALIGN_Y_CENTER },
                                            },
                                        }) {
                                            CLAY({
                                                .layout = { .padding = { 5, 5, 1, 1 } },
                                                .backgroundColor = act ? accent : card_hi,
                                                .cornerRadius = CLAY_CORNER_RADIUS(4),
                                            }) {
                                                CLAY_TEXT(str_arena_cstr(&app->sarena, snum),
                                                          CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = act ? bg : text_dim }));
                                            }
                                            CLAY_TEXT(str_arena_cstr(&app->sarena, qlbl),
                                                      CLAY_TEXT_CONFIG({ .fontId = act ? FLY_FONT_UI_BOLD : FLY_FONT_UI, .fontSize = 12, .textColor = act ? text_hi : text_dim }));
                                            if (app->qworkers[s].running) {
                                                CLAY_TEXT(CLAY_STRING("Working"),
                                                          CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI, .fontSize = 12, .textColor = accent }));
                                            }
                                            CLAY({ .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(1) } } }) {}
                                            if (app->q_queue_len[s] > 0) {
                                                char qn[32];
                                                snprintf(qn, sizeof(qn), "%zu queued", app->q_queue_len[s]);
                                                CLAY({
                                                    .id = CLAY_IDI("GridQueue", (uint32_t)s),
                                                    .layout = { .padding = { 8, 8, 4, 4 } },
                                                    .backgroundColor = Clay_Hovered() ? err_bg : card_hi,
                                                    .cornerRadius = CLAY_CORNER_RADIUS(4),
                                                }) {
                                                    CLAY_TEXT(str_arena_cstr(&app->sarena, Clay_Hovered() ? "Clear queue" : qn),
                                                              CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI, .fontSize = 12, .textColor = text_dim }));
                                                }
                                            }
                                            if (app->qworkers[s].running) {
                                                CLAY({
                                                    .id = CLAY_IDI("GridStop", (uint32_t)s),
                                                    .layout = { .padding = { 8, 8, 4, 4 } },
                                                    .backgroundColor = err_bg,
                                                    .cornerRadius = CLAY_CORNER_RADIUS(4),
                                                }) {
                                                    CLAY_TEXT(CLAY_STRING("Stop"),
                                                              CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI_BOLD, .fontSize = 12, .textColor = red }));
                                                }
                                            }
                                            if (app->grid_sids[s][0]) {
                                                CLAY({
                                                    .id = CLAY_IDI("GridWT", (uint32_t)s),
                                                    .layout = { .padding = { 8, 8, 4, 4 } },
                                                    .backgroundColor = app->grid_use_worktrees ? accent_bg : (Clay_Hovered() ? card_hi : (Clay_Color){ 0, 0, 0, 0 }),
                                                    .cornerRadius = CLAY_CORNER_RADIUS(4),
                                                }) {
                                                    CLAY_TEXT(CLAY_STRING("Isolated"),
                                                              CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = app->grid_use_worktrees ? accent : text_dim }));
                                                }
                                                CLAY({
                                                    .id = CLAY_IDI("GridMax", (uint32_t)s),
                                                    .layout = { .padding = { 7, 7, 6, 6 }, .childAlignment = { .x = CLAY_ALIGN_X_CENTER, .y = CLAY_ALIGN_Y_CENTER } },
                                                    .backgroundColor = Clay_Hovered() ? card_hi : (Clay_Color){ 0, 0, 0, 0 },
                                                    .cornerRadius = CLAY_CORNER_RADIUS(4),
                                                }) {
                                                    emit_ui_icon(app, FLY_ICON_MAXIMIZE, 12.0f, Clay_Hovered() ? text_hi : text_dim);
                                                }
                                            } else {
                                                CLAY({
                                                    .id = CLAY_IDI("GridOpen", (uint32_t)s),
                                                    .layout = { .padding = { 8, 8, 4, 4 } },
                                                    .backgroundColor = Clay_Hovered() ? accent_bg : (Clay_Color){ 0, 0, 0, 0 },
                                                    .cornerRadius = CLAY_CORNER_RADIUS(4),
                                                }) {
                                                    CLAY_TEXT(CLAY_STRING("Open..."),
                                                              CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = accent }));
                                                }
                                                CLAY({
                                                    .id = CLAY_IDI("GridNew", (uint32_t)s),
                                                    .layout = { .padding = { 8, 8, 4, 4 } },
                                                    .backgroundColor = Clay_Hovered() ? accent_bg : (Clay_Color){ 0, 0, 0, 0 },
                                                    .cornerRadius = CLAY_CORNER_RADIUS(4),
                                                }) {
                                                    CLAY_TEXT(CLAY_STRING("+ New"),
                                                              CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = accent }));
                                                }
                                            }
                                        }
                                        if (bl->count == 0) {
                                            CLAY_TEXT(str_arena_cstr(&app->sarena, app->grid_sids[s][0] ? "Empty session. Click here, then type below" : "Open a session here, or start a new one"),
                                                      CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI, .fontSize = 12, .textColor = text_dim }));
                                        } else {
                                            /* shortcut: only the last 60 blocks are drawn; maximize the pane to see older ones */
                                            size_t start = bl->count > 60 ? bl->count - 60 : 0;
                                            CLAY({
                                                .id = CLAY_IDI("PaneBody", (uint32_t)s),
                                                .layout = {
                                                    .layoutDirection = CLAY_TOP_TO_BOTTOM,
                                                    .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_GROW(0) },
                                                    .childGap = 6,
                                                },
                                                .clip = { .vertical = true, .childOffset = Clay_GetScrollOffset() },
                                            }) {
                                                for (size_t bi = start; bi < bl->count; bi++) {
                                                    emit_pane_block(app, &bl->items[bi], fmaxf(60.0f, col_w[gc] - 24.0f), accent, text_dim, red);
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                } else CLAY({
                    .id = CLAY_ID("Stream"),
                    .layout = {
                        .layoutDirection = CLAY_TOP_TO_BOTTOM,
                        .sizing = { CLAY_SIZING_FIXED(fmaxf(0.0f, pane_w - side_pad * 2.0f)), CLAY_SIZING_FIXED(stream_h) },
                        .padding = { .right = 12 }, /* room for the scrollbar */
                        .childGap = (uint16_t)STREAM_GAP,
                    },
                    .clip = { .horizontal = true, .vertical = true, .childOffset = Clay_GetScrollOffset() },
                }) {
                    if (app->show_favorites) {
                        /* Reverse-chronological /favorites summary page */
                        CLAY({
                            .layout = {
                                .layoutDirection = CLAY_LEFT_TO_RIGHT,
                                .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) },
                                .padding = { 14, 14, 10, 10 },
                                .childGap = 10,
                                .childAlignment = { .y = CLAY_ALIGN_Y_CENTER },
                            },
                            .backgroundColor = card,
                            .cornerRadius = CLAY_CORNER_RADIUS(9),
                            .border = { .color = border, .width = { 1, 1, 1, 1, 0 } },
                        }) {
                            char fhdr[96];
                            snprintf(fhdr, sizeof(fhdr), "Favorites (%zu) — newest first", app->favorite_count);
                            CLAY_TEXT(str_arena_cstr(&app->sarena, fhdr),
                                      CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI_BOLD, .fontSize = 15, .textColor = text_hi }));
                            CLAY({ .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(1) } } }) {}
                            CLAY({
                                .id = CLAY_ID("FavBackBtn"),
                                .layout = { .padding = { 12, 12, 5, 5 } },
                                .backgroundColor = Clay_Hovered() ? accent_bg : bg,
                                .cornerRadius = CLAY_CORNER_RADIUS(6),
                                .border = { .color = accent, .width = { 1, 1, 1, 1, 0 } },
                            }) {
                                CLAY_TEXT(CLAY_STRING("Back to Stream"),
                                          CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = accent }));
                            }
                        }

                        if (app->favorite_count == 0) {
                            CLAY({
                                .layout = { .layoutDirection = CLAY_TOP_TO_BOTTOM, .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) }, .padding = { 18, 18, 18, 18 } },
                                .backgroundColor = card,
                                .cornerRadius = CLAY_CORNER_RADIUS(9),
                                .border = { .color = border, .width = { 1, 1, 1, 1, 0 } },
                            }) {
                                emit_wrapped_text(app,
                                                  "No favorites saved yet. Click 'Fav' on any response, code, diff, or tool block to save it here for quick jumping.",
                                                  115, FLY_FONT_UI, 14, stream_inner_w, text_dim);
                            }
                        } else {
                            for (size_t fi = 0; fi < app->favorite_count; fi++) {
                                const fly_favorite_record_t *fv = &app->favorites[fi];
                                time_t sec = (time_t)(fv->created_at_ms / 1000u);
                                struct tm ltm;
                                localtime_r(&sec, &ltm);
                                char tsbuf[32];
                                strftime(tsbuf, sizeof(tsbuf), "%Y-%m-%d %H:%M", &ltm);
                                char sbadge[160];
                                if (fv->session_name[0]) snprintf(sbadge, sizeof(sbadge), "%s", fv->session_name);
                                else snprintf(sbadge, sizeof(sbadge), "%.10s", fv->session_id);

                                CLAY({
                                    .id = CLAY_IDI("FavCard", (uint32_t)fi),
                                    .layout = {
                                        .layoutDirection = CLAY_TOP_TO_BOTTOM,
                                        .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) },
                                        .padding = { 14, 14, 10, 10 },
                                        .childGap = 6,
                                    },
                                    .backgroundColor = card,
                                    .cornerRadius = CLAY_CORNER_RADIUS(9),
                                    .border = { .color = border, .width = { 1, 1, 1, 1, 0 } },
                                }) {
                                    CLAY({
                                        .layout = {
                                            .layoutDirection = CLAY_LEFT_TO_RIGHT,
                                            .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) },
                                            .childGap = 8,
                                            .childAlignment = { .y = CLAY_ALIGN_Y_CENTER },
                                        },
                                    }) {
                                        CLAY_TEXT(str_arena_cstr(&app->sarena, tsbuf),
                                                  CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = text_dim }));
                                        CLAY({
                                            .layout = { .padding = { 7, 7, 2, 2 } },
                                            .backgroundColor = bg,
                                            .cornerRadius = CLAY_CORNER_RADIUS(4),
                                            .border = { .color = border, .width = { 1, 1, 1, 1, 0 } },
                                        }) {
                                            CLAY_TEXT(str_arena_cstr(&app->sarena, fv->block_kind),
                                                      CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = accent }));
                                        }
                                        CLAY_TEXT(str_arena_cstr(&app->sarena, sbadge),
                                                  CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = text_dim }));
                                        CLAY({ .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(1) } } }) {}
                                        CLAY({
                                            .id = CLAY_IDI("FavJump", (uint32_t)fi),
                                            .layout = { .padding = { 10, 10, 3, 3 } },
                                            .backgroundColor = Clay_Hovered() ? accent_bg : bg,
                                            .cornerRadius = CLAY_CORNER_RADIUS(4),
                                            .border = { .color = accent, .width = { 1, 1, 1, 1, 0 } },
                                        }) {
                                            CLAY_TEXT(CLAY_STRING("Jump"),
                                                      CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = accent }));
                                        }
                                        CLAY({
                                            .id = CLAY_IDI("FavCopy", (uint32_t)fi),
                                            .layout = { .padding = { 8, 8, 3, 3 } },
                                            .backgroundColor = Clay_Hovered() ? card_hi : bg,
                                            .cornerRadius = CLAY_CORNER_RADIUS(4),
                                            .border = { .color = border, .width = { 1, 1, 1, 1, 0 } },
                                        }) {
                                            CLAY_TEXT(CLAY_STRING("Copy"),
                                                      CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = text_dim }));
                                        }
                                        CLAY({
                                            .id = CLAY_IDI("FavDel", (uint32_t)fi),
                                            .layout = { .padding = { 8, 8, 3, 3 } },
                                            .backgroundColor = Clay_Hovered() ? err_bg : bg,
                                            .cornerRadius = CLAY_CORNER_RADIUS(4),
                                            .border = { .color = border, .width = { 1, 1, 1, 1, 0 } },
                                        }) {
                                            CLAY_TEXT(CLAY_STRING("Remove"),
                                                      CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = red }));
                                        }
                                    }
                                    emit_wrapped_text(app, fv->snippet, strlen(fv->snippet), FLY_FONT_UI, 14, stream_inner_w, text_hi);
                                }
                            }
                        }
                    } else if (app->blocks.count == 0) {
                        bool setup = setup_visible(app);
                        float card_w = fminf(560.0f, stream_inner_w);
                        CLAY({
                            .layout = {
                                .layoutDirection = CLAY_TOP_TO_BOTTOM,
                                .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(fmaxf(180.0f, stream_h - 40.0f)) },
                                .childAlignment = { .x = CLAY_ALIGN_X_CENTER, .y = CLAY_ALIGN_Y_CENTER },
                                .childGap = 12,
                            },
                        }) {
                            CLAY_TEXT(str_arena_cstr(&app->sarena, setup ? "Set up fly" : "What are you working on?"),
                                      CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI_BOLD, .fontSize = 22, .textColor = text_hi }));
                            if (setup) emit_setup(app, card_w);
                            CLAY({ .layout = { .layoutDirection = CLAY_LEFT_TO_RIGHT, .childGap = 8, .padding = { 0, 0, 4, 0 } } }) {
                                emit_text_button(app, CLAY_ID("TryExplain"), "Explain this repo", false);
                                emit_text_button(app, CLAY_ID("TryReview"), "Review my changes", false);
                                emit_text_button(app, CLAY_ID("TryTour"), "Take a tour", false);
                            }
                            int more[FLY_DISCOVER_SHOWN];
                            int mn = discover_items(app, more);
                            if (mn > 0) {
                                CLAY({ .layout = { .layoutDirection = CLAY_LEFT_TO_RIGHT, .childGap = 8 } }) {
                                    for (int i = 0; i < mn; i++) emit_text_button(app, CLAY_IDI("Discover", (uint32_t)more[i]), k_discover[more[i]].label, false);
                                }
                            }
                            CLAY_TEXT(CLAY_STRING(FLY_MOD_LABEL "+K for commands and sessions"),
                                      CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI, .fontSize = 13, .textColor = text_dim }));
                        }
                    } else {
                        float win_top = 0.0f, win_bot = 0.0f, block_y = 0.0f, skipped_h = 0.0f;
                        stream_window(app, stream_inner_w, stream_h, &win_top, &win_bot);
                        for (size_t i = 0; i < app->blocks.count; i++) {
                            fly_ui_block_t *blk = &app->blocks.items[i];
                            float block_top = block_y;
                            block_y += block_h(blk);
                            blk->lay_drawn = !blk->folded && block_top + blk->lay_h >= win_top && block_top <= win_bot;
                            if (!blk->lay_drawn) {
                                skipped_h += block_h(blk);
                                if (i + 1 == app->blocks.count) emit_stream_gap(skipped_h);
                                continue;
                            }
                            emit_stream_gap(skipped_h);
                            skipped_h = 0.0f;
                            Clay_Color cbg = card;
                            Clay_Color cbd = border;
                            Clay_Color hdr_c = text_dim;
                            Clay_BorderWidth bw = { 0, 0, 0, 0, 0 };
                            uint16_t pad_x = 10, pad_y = 6;
                            bool collapsible = (blk->kind == FLY_BLK_THINKING || blk->kind == FLY_BLK_TOOL ||
                                                blk->kind == FLY_BLK_DIFF || blk->kind == FLY_BLK_CHART ||
                                                blk->kind == FLY_BLK_GRAPH || blk->kind == FLY_BLK_TABLE ||
                                                blk->kind == FLY_BLK_WIDGET || blk->kind == FLY_BLK_SVG ||
                                                blk->kind == FLY_BLK_IMAGE);

                            if (blk->kind == FLY_BLK_PROSE) {
                                /* Borderless proportional prose directly on canvas */
                                cbg = (Clay_Color){ 0, 0, 0, 0 };
                                bw = (Clay_BorderWidth){ 0, 0, 0, 0, 0 };
                                pad_x = 2; pad_y = 4;
                            } else if (blk->kind == FLY_BLK_USER) {
                                /* Font-differentiated prompt: monospace + accent left rail, zero bubble box */
                                cbg = (Clay_Color){ 0, 0, 0, 0 };
                                cbd = accent;
                                bw = (Clay_BorderWidth){ 2, 0, 0, 0, 0 };
                                pad_x = 10; pad_y = 3;
                                hdr_c = accent;
                            } else if (blk->kind == FLY_BLK_THINKING) {
                                cbg = (Clay_Color){ 0, 0, 0, 0 };
                                bw = (Clay_BorderWidth){ 2, 0, 0, 0, 0 };
                            } else if (blk->kind == FLY_BLK_ERROR) {
                                cbg = err_bg; cbd = (Clay_Color){ red.r, red.g, red.b, 90 }; hdr_c = red;
                            } else if (blk->kind == FLY_BLK_TOOL) {
                                cbg = card;
                                bw = (Clay_BorderWidth){ 0, 0, 0, 0, 0 };
                                pad_x = 10; pad_y = 4;
                                hdr_c = blk->is_error ? red : (blk->is_running ? accent : text_dim);
                            }

                            if (app->selected_block_id == blk->id) {
                                cbd = (Clay_Color){ accent.r, accent.g, accent.b, 180 };
                                if (bw.left == 0 && bw.top == 0) bw = (Clay_BorderWidth){ 2, 0, 0, 0, 0 };
                            }
                            {
                                bool fcur = false;
                                if (gui_find_block_matched(&app->find, blk->id, &fcur)) {
                                    cbd = fcur ? accent : (Clay_Color){ amber.r, amber.g, amber.b, 200 };
                                    if (bw.left < 3) bw.left = 3;
                                }
                            }
                            CLAY({
                                .id = CLAY_IDI("BlockCard", blk->id),
                                .layout = {
                                    .layoutDirection = CLAY_TOP_TO_BOTTOM,
                                    .sizing = { CLAY_SIZING_FIXED(fmaxf(0.0f, pane_w - side_pad * 2.0f - 12.0f)), CLAY_SIZING_FIT(0) },
                                    .padding = { pad_x, pad_x, pad_y, pad_y },
                                    .childGap = 3,
                                },
                                .backgroundColor = cbg,
                                .cornerRadius = (blk->kind == FLY_BLK_THINKING || blk->kind == FLY_BLK_USER) ? (Clay_CornerRadius){ 0, 4, 4, 0 } : CLAY_CORNER_RADIUS(8),
                                .border = { .color = cbd, .width = bw },
                            }) {
                                bool card_hovered = Clay_Hovered();
                                bool hide_title = (blk->kind == FLY_BLK_USER || blk->kind == FLY_BLK_PROSE) &&
                                                  (strcmp(blk->title, "You") == 0 || strcmp(blk->title, "Assistant") == 0) &&
                                                  blk->meta[0] == '\0';
                                bool emit_hdr = !hide_title;
                                if (blk->group_n > 0) emit_group_row(app, i);
                                if (blk->group_n > 0 && !blk->group_open) emit_hdr = false;
                                if (emit_hdr) {
                                    Clay_ElementDeclaration hdr_decl = {
                                        .id = CLAY_IDI("BlockHdr", blk->id),
                                        .layout = {
                                            .layoutDirection = CLAY_LEFT_TO_RIGHT,
                                            .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(26) },
                                            .childGap = 6,
                                            .childAlignment = { .y = CLAY_ALIGN_Y_CENTER },
                                        },
                                    };
                                    CLAY(hdr_decl) {
                                    if (!hide_title) {
                                        if (collapsible) emit_ui_icon(app, blk->collapsed ? FLY_ICON_CHEVRON_RIGHT : FLY_ICON_CHEVRON_DOWN, 12.0f, text_dim);
                                        uint16_t title_font = (blk->kind == FLY_BLK_TOOL || blk->kind == FLY_BLK_THINKING) ? FLY_FONT_UI : FLY_FONT_MONO;
                                        uint16_t title_sz = (blk->kind == FLY_BLK_TOOL || blk->kind == FLY_BLK_THINKING) ? 13 : 14;
                                        CLAY_TEXT(str_arena_cstr(&app->sarena, blk->title),
                                                  CLAY_TEXT_CONFIG({ .fontId = title_font, .fontSize = title_sz, .textColor = hdr_c }));
                                        if (blk->summary[0]) {
                                            /* About 7.5px per character; the rest of the row holds status and actions. */
                                            size_t room = stream_inner_w > 420.0f ? (size_t)((stream_inner_w - 300.0f) / 7.5f) : 16u;
                                            size_t sn = fly_utf8_clip(blk->summary, strlen(blk->summary), room);
                                            char sbuf[176];
                                            snprintf(sbuf, sizeof(sbuf), "%.*s%s", (int)sn, blk->summary, blk->summary[sn] ? "..." : "");
                                            CLAY_TEXT(str_arena_cstr(&app->sarena, sbuf),
                                                      CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 13, .textColor = text_hi, .wrapMode = CLAY_TEXT_WRAP_NONE }));
                                        }
                                        if (blk->is_running) {
                                            char rbuf[48];
                                            snprintf(rbuf, sizeof(rbuf), "running %.0fs", (double)(fly_now_ms() - blk->start_ms) / 1000.0);
                                            CLAY_TEXT(str_arena_cstr(&app->sarena, rbuf),
                                                      CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = accent }));
                                        } else if (blk->meta[0]) {
                                            CLAY_TEXT(str_arena_cstr(&app->sarena, blk->meta),
                                                      CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = blk->kind != FLY_BLK_TOOL ? text_dim : (blk->is_error ? red : green) }));
                                        }
                                        if (blk->allowed_by[0]) {
                                            char abuf[80];
                                            snprintf(abuf, sizeof(abuf), strncmp(blk->allowed_by, "in sandbox", 10) == 0 || strncmp(blk->allowed_by, "by you", 6) == 0 ? "allowed %s" : "allowed: %s", blk->allowed_by);
                                            CLAY_TEXT(str_arena_cstr(&app->sarena, abuf),
                                                      CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = text_dim, .wrapMode = CLAY_TEXT_WRAP_NONE }));
                                        }
                                        CLAY({ .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(1) } } }) {}
                                    }
                                    if (blk->kind == FLY_BLK_DIFF && (card_hovered || blk->diff_split)) {
                                        CLAY({
                                            .id = CLAY_IDI("DiffSplitBtn", blk->id),
                                            .layout = { .padding = { 8, 8, 4, 4 } },
                                            .backgroundColor = blk->diff_split ? accent_bg : bg,
                                            .cornerRadius = CLAY_CORNER_RADIUS(4),
                                            .border = { .color = blk->diff_split ? accent : border, .width = { 1, 1, 1, 1, 0 } },
                                        }) {
                                            CLAY_TEXT(str_arena_cstr(&app->sarena, blk->diff_split ? "Unified" : "Split"),
                                                      CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = blk->diff_split ? accent : text_dim }));
                                        }
                                    }
                                    if (blk->kind == FLY_BLK_TABLE && blk->viz_data && card_hovered) {
                                        CLAY({
                                            .id = CLAY_IDI("TableToChartBtn", blk->id),
                                            .layout = { .padding = { 8, 8, 4, 4 } },
                                            .backgroundColor = Clay_Hovered() ? accent_bg : bg,
                                            .cornerRadius = CLAY_CORNER_RADIUS(4),
                                            .border = { .color = accent, .width = { 1, 1, 1, 1, 0 } },
                                        }) {
                                            CLAY_TEXT(CLAY_STRING("As Chart"),
                                                      CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = accent }));
                                        }
                                    }
                                    if (blk->kind == FLY_BLK_CHART && blk->viz_data && card_hovered) {
                                        const fly_viz_chart_t *vc = (const fly_viz_chart_t *)blk->viz_data;
                                        if (vc->kind == FLY_CHART_BAR || vc->kind == FLY_CHART_LINE) {
                                            CLAY({
                                                .id = CLAY_IDI("ChartToggleBtn", blk->id),
                                                .layout = { .padding = { 8, 8, 4, 4 } },
                                                .backgroundColor = Clay_Hovered() ? accent_bg : bg,
                                                .cornerRadius = CLAY_CORNER_RADIUS(4),
                                                .border = { .color = border, .width = { 1, 1, 1, 1, 0 } },
                                            }) {
                                                CLAY_TEXT(str_arena_cstr(&app->sarena, vc->kind == FLY_CHART_BAR ? "Line" : "Bar"),
                                                          CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = text_dim }));
                                            }
                                        }
                                    }
                                    if (blk->kind == FLY_BLK_SVG && blk->text && blk->len > 0 && (card_hovered || blk->show_raw)) {
                                        CLAY({
                                            .id = CLAY_IDI("SvgRawBtn", blk->id),
                                            .layout = { .padding = { 8, 8, 4, 4 } },
                                            .backgroundColor = blk->show_raw ? accent_bg : (Clay_Hovered() ? card_hi : (Clay_Color){ 0, 0, 0, 0 }),
                                            .cornerRadius = CLAY_CORNER_RADIUS(4),
                                        }) {
                                            CLAY_TEXT(str_arena_cstr(&app->sarena, blk->show_raw ? "Rendered" : "Raw SVG"),
                                                      CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = blk->show_raw ? accent : text_dim }));
                                        }
                                    }
                                    if (card_hovered && blk->kind == FLY_BLK_USER && blk->text && blk->len > 0) {
                                        CLAY({
                                            .id = CLAY_IDI("EditUserBtn", blk->id),
                                            .layout = { .padding = { 8, 8, 4, 4 } },
                                            .backgroundColor = Clay_Hovered() ? card_hi : (Clay_Color){ 0, 0, 0, 0 },
                                            .cornerRadius = CLAY_CORNER_RADIUS(4),
                                        }) {
                                            CLAY_TEXT(CLAY_STRING("Edit"),
                                                      CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = text_dim }));
                                        }
                                        CLAY({
                                            .id = CLAY_IDI("RegenUserBtn", blk->id),
                                            .layout = { .padding = { 8, 8, 4, 4 } },
                                            .backgroundColor = Clay_Hovered() ? card_hi : (Clay_Color){ 0, 0, 0, 0 },
                                            .cornerRadius = CLAY_CORNER_RADIUS(4),
                                        }) {
                                            CLAY_TEXT(CLAY_STRING("Retry"),
                                                      CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = accent }));
                                        }
                                        CLAY({
                                            .id = CLAY_IDI("RewindUserBtn", blk->id),
                                            .layout = { .padding = { 8, 8, 4, 4 } },
                                            .backgroundColor = Clay_Hovered() ? err_bg : (Clay_Color){ 0, 0, 0, 0 },
                                            .cornerRadius = CLAY_CORNER_RADIUS(4),
                                        }) {
                                            CLAY_TEXT(CLAY_STRING("Rewind"),
                                                      CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = text_dim }));
                                        }
                                        CLAY({
                                            .id = CLAY_IDI("XrayUserBtn", blk->id),
                                            .layout = { .padding = { 8, 8, 4, 4 } },
                                            .backgroundColor = Clay_Hovered() ? accent_bg : (Clay_Color){ 0, 0, 0, 0 },
                                            .cornerRadius = CLAY_CORNER_RADIUS(4),
                                        }) {
                                            CLAY_TEXT(CLAY_STRING("X-ray"),
                                                      CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = accent }));
                                        }
                                    }
                                    }
                                }

                                if (!blk->collapsed && blk->kind == FLY_BLK_WIDGET && blk->viz_data) {
                                    fly_widget_tree_t *wt = (fly_widget_tree_t *)blk->viz_data;
                                    emit_widget_node(app, blk->id, wt->root, stream_inner_w);
                                    if (wt->last_action_json[0]) {
                                        CLAY({
                                            .layout = {
                                                .layoutDirection = CLAY_LEFT_TO_RIGHT,
                                                .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) },
                                                .padding = { 8, 8, 6, 6 },
                                                .childGap = 8,
                                                .childAlignment = { .y = CLAY_ALIGN_Y_CENTER },
                                            },
                                            .backgroundColor = bg,
                                            .cornerRadius = CLAY_CORNER_RADIUS(6),
                                            .border = { .color = border, .width = { 1, 1, 1, 1, 0 } },
                                        }) {
                                            CLAY({ .layout = { .layoutDirection = CLAY_TOP_TO_BOTTOM, .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) } } }) {
                                                emit_wrapped_text(app, wt->last_action_json, strlen(wt->last_action_json),
                                                                  FLY_FONT_MONO, 12, stream_inner_w - 130.0f, text_hi);
                                            }
                                            CLAY({
                                                .id = CLAY_IDI("SendActionBtn", blk->id),
                                                .layout = { .padding = { 10, 10, 4, 4 } },
                                                .backgroundColor = Clay_Hovered() ? accent_bg : card_hi,
                                                .cornerRadius = CLAY_CORNER_RADIUS(5),
                                                .border = { .color = accent, .width = { 1, 1, 1, 1, 0 } },
                                            }) {
                                                CLAY_TEXT(CLAY_STRING("Send to Agent"),
                                                          CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = accent }));
                                            }
                                        }
                                    }
                                } else if (!blk->collapsed && blk->kind == FLY_BLK_SVG && blk->text && blk->len > 0 && g_blk_viz_tag_count < 64) {
                                    fly_ui_block_t *mb = (fly_ui_block_t *)blk;
                                    if (!mb->viz_data && !mb->svg_failed) {
                                        uint8_t *rgba = nullptr;
                                        uint32_t rw = 0, rh = 0;
                                        float lw = 0.0f, lh = 0.0f;
                                        uint32_t max_lw = (uint32_t)(stream_inner_w > 120.0f ? stream_inner_w - 20.0f : 320.0f);
                                        if (fly_svg_rasterize_themed(mb->text, mb->len, app->dpi, max_lw, app->theme_is_light, &rgba, &rw, &rh, &lw, &lh)) {
                                            SDL_GPUTexture *tex = fly_gpu_create_image_rgba(&app->gpu, rgba, rw, rh);
                                            free(rgba);
                                            if (tex) {
                                                mb->viz_data = tex;
                                                mb->img_w = lw;
                                                mb->img_h = lh;
                                            } else {
                                                mb->svg_failed = true;
                                            }
                                        } else {
                                            mb->svg_failed = true;
                                        }
                                    }
                                    if (mb->show_raw || !mb->viz_data) {
                                        emit_code_lines(app, blk, stream_inner_w);
                                    } else {
                                        fly_viz_tag_t *vt = &g_blk_viz_tags[g_blk_viz_tag_count++];
                                        vt->kind = VIZ_BLOB_IMAGE;
                                        vt->ptr = mb->viz_data;
                                        CLAY({
                                            .layout = { .padding = { 10, 10, 10, 10 } },
                                            .backgroundColor = bg,
                                            .cornerRadius = CLAY_CORNER_RADIUS(8),
                                            .border = { .color = border, .width = { 1, 1, 1, 1, 0 } },
                                        }) {
                                            CLAY({
                                                .layout = { .sizing = { CLAY_SIZING_FIXED(mb->img_w), CLAY_SIZING_FIXED(mb->img_h) } },
                                                .custom = { .customData = vt },
                                            }) {}
                                        }
                                    }
                                } else if (!blk->collapsed && blk->kind == FLY_BLK_IMAGE && blk->viz_data && g_blk_viz_tag_count < 64) {
                                    fly_viz_tag_t *vt = &g_blk_viz_tags[g_blk_viz_tag_count++];
                                    vt->kind = VIZ_BLOB_IMAGE;
                                    vt->ptr = blk->viz_data;
                                    float iw = blk->img_w > 1.0f ? blk->img_w : 160.0f;
                                    float ih = blk->img_h > 1.0f ? blk->img_h : 160.0f;
                                    CLAY({
                                        .layout = { .sizing = { CLAY_SIZING_FIXED(iw), CLAY_SIZING_FIXED(ih) } },
                                        .custom = { .customData = vt },
                                    }) {}
                                } else if (!blk->collapsed && blk->kind == FLY_BLK_CHART && blk->viz_data && g_blk_viz_tag_count < 64) {
                                    fly_viz_chart_t *vc = (fly_viz_chart_t *)blk->viz_data;
                                    float ch = (vc->kind == FLY_CHART_SPARKLINE) ? 54.0f : (vc->kind == FLY_CHART_FLAMEGRAPH ? 124.0f : 230.0f);
                                    fly_viz_tag_t *vt = &g_blk_viz_tags[g_blk_viz_tag_count++];
                                    vt->kind = VIZ_BLOCK_CHART;
                                    vt->ptr = vc;
                                    CLAY({
                                        .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(ch) } },
                                        .custom = { .customData = vt },
                                    }) {}
                                } else if (!blk->collapsed && blk->kind == FLY_BLK_GRAPH && blk->viz_data && g_blk_viz_tag_count < 64) {
                                    fly_viz_graph_t *vg = (fly_viz_graph_t *)blk->viz_data;
                                    CLAY({
                                        .layout = { .layoutDirection = CLAY_LEFT_TO_RIGHT, .childGap = 6 },
                                    }) {
                                        const char *zlabels[3] = { "-", "+", "Reset" };
                                        for (int z = 0; z < 3; z++) {
                                            CLAY({
                                                .id = CLAY_IDI("GraphZoom", blk->id * 4 + (uint32_t)z),
                                                .layout = { .padding = { 10, 10, 3, 3 } },
                                                .backgroundColor = Clay_Hovered() ? accent_bg : bg,
                                                .cornerRadius = CLAY_CORNER_RADIUS(5),
                                                .border = { .color = border, .width = { 1, 1, 1, 1, 0 } },
                                            }) {
                                                CLAY_TEXT(str_arena_cstr(&app->sarena, zlabels[z]),
                                                          CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = text_hi }));
                                            }
                                        }
                                    }
                                    fly_viz_tag_t *vt = &g_blk_viz_tags[g_blk_viz_tag_count++];
                                    vt->kind = VIZ_BLOCK_GRAPH;
                                    vt->ptr = vg;
                                    CLAY({
                                        .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(260) } },
                                        .backgroundColor = bg,
                                        .cornerRadius = CLAY_CORNER_RADIUS(7),
                                        .custom = { .customData = vt },
                                    }) {}
                                } else if (!blk->collapsed && blk->kind == FLY_BLK_TABLE && blk->viz_data) {
                                    fly_viz_table_t *tb = (fly_viz_table_t *)blk->viz_data;
                                    CLAY_TEXT(str_arena_cstr(&app->sarena, tb->title),
                                              CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI, .fontSize = 13, .textColor = text_hi }));
                                    CLAY({
                                        .layout = {
                                            .layoutDirection = CLAY_TOP_TO_BOTTOM,
                                            .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) },
                                        },
                                        .cornerRadius = CLAY_CORNER_RADIUS(6),
                                        .border = { .color = border, .width = { 1, 1, 1, 1, 0 } },
                                    }) {
                                        /* Header row (click column to sort asc/desc) */
                                        CLAY({
                                            .layout = {
                                                .layoutDirection = CLAY_LEFT_TO_RIGHT,
                                                .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) },
                                                .padding = { 10, 10, 7, 7 },
                                            },
                                            .backgroundColor = card_hi,
                                        }) {
                                            for (size_t c = 0; c < tb->col_count; c++) {
                                                CLAY({
                                                    .id = CLAY_IDI("TblHdr", blk->id * 16 + (uint32_t)c),
                                                    .layout = {
                                                        .sizing = { CLAY_SIZING_PERCENT(1.0f / (float)tb->col_count), CLAY_SIZING_FIT(0) },
                                                        .childGap = 5,
                                                        .childAlignment = { .y = CLAY_ALIGN_Y_CENTER },
                                                    },
                                                }) {
                                                    if (tb->sort_col == (int)c) emit_ui_icon(app, tb->sort_desc ? FLY_ICON_CHEVRON_DOWN : FLY_ICON_CHEVRON_UP, 11.0f, accent);
                                                    CLAY_TEXT(str_arena_cstr(&app->sarena, tb->headers[c]),
                                                              CLAY_TEXT_CONFIG({
                                                                  .fontId = FLY_FONT_MONO, .fontSize = 12,
                                                                  .textColor = (tb->sort_col == (int)c) ? accent : text_hi
                                                              }));
                                                }
                                            }
                                        }
                                        /* Data rows */
                                        for (size_t r = 0; r < tb->row_count; r++) {
                                            size_t ri = tb->order[r];
                                            CLAY({
                                                .layout = {
                                                    .layoutDirection = CLAY_LEFT_TO_RIGHT,
                                                    .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) },
                                                    .padding = { 10, 10, 6, 6 },
                                                },
                                                .backgroundColor = (r % 2 == 1)
                                                    ? bg
                                                    : card,
                                                .border = { .color = border, .width = { 0, 0, 1, 0, 0 } },
                                            }) {
                                                for (size_t c = 0; c < tb->col_count; c++) {
                                                    CLAY({
                                                        .layout = {
                                                            .sizing = { CLAY_SIZING_PERCENT(1.0f / (float)tb->col_count), CLAY_SIZING_FIT(0) },
                                                        },
                                                    }) {
                                                        CLAY_TEXT(str_arena_cstr(&app->sarena, tb->rows[ri][c]),
                                                                  CLAY_TEXT_CONFIG({
                                                                      .fontId = tb->is_numeric[c] ? FLY_FONT_MONO : FLY_FONT_UI,
                                                                      .fontSize = 12,
                                                                      .textColor = text_hi
                                                                  }));
                                                    }
                                                }
                                            }
                                        }
                                    }
                                } else if (!blk->collapsed && blk->kind == FLY_BLK_TOOL) {
                                    if (blk->args && strcmp(blk->args, blk->summary) != 0) { /* the header already shows short commands */
                                        CLAY_TEXT(CLAY_STRING("Input"), CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI_BOLD, .fontSize = 12, .textColor = text_dim }));
                                        size_t an = fly_utf8_clip(blk->args, strlen(blk->args), 16384);
                                        emit_wrapped_text(app, blk->args, an, FLY_FONT_MONO, 12, stream_inner_w, text_dim);
                                        if (blk->args[an]) CLAY_TEXT(CLAY_STRING("Input shortened to 16 KB"), CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI, .fontSize = 12, .textColor = text_dim }));
                                    }
                                    CLAY({ .layout = { .childGap = 10, .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } } }) {
                                        CLAY_TEXT(str_arena_cstr(&app->sarena, !blk->output_id[0] ? "Output" : blk->output_full ? "Full output" : "Output the model got"),
                                                  CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI_BOLD, .fontSize = 12, .textColor = text_dim }));
                                        if (blk->output_id[0]) {
                                            CLAY({
                                                .id = CLAY_IDI("FullOutBtn", blk->id),
                                                .layout = { .padding = { 8, 8, 4, 4 } },
                                                .backgroundColor = Clay_Hovered() ? accent_bg : bg,
                                                .cornerRadius = CLAY_CORNER_RADIUS(4),
                                                .border = { .color = border, .width = { 1, 1, 1, 1, 0 } },
                                            }) {
                                                CLAY_TEXT(str_arena_cstr(&app->sarena, blk->output_full ? "Show what the model got" : "Show full output"),
                                                          CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI, .fontSize = 12, .textColor = accent }));
                                            }
                                        }
                                    }
                                    if (blk->text && blk->len > 0) {
                                        emit_wrapped_text_sel(app, blk->id, 0, blk->text, blk->len, FLY_FONT_MONO, 13, stream_inner_w, text_hi);
                                    } else {
                                        CLAY_TEXT(str_arena_cstr(&app->sarena, blk->is_running ? "Nothing yet" : "No output"),
                                                  CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI, .fontSize = 12, .textColor = text_dim }));
                                    }
                                } else if (!blk->collapsed && blk->text && blk->len > 0) {
                                            if (blk->kind == FLY_BLK_DIFF) {
                                        emit_diff_block(app, (fly_ui_block_t *)blk, stream_inner_w);
                                    } else if (blk->kind == FLY_BLK_CODE) {
                                        emit_code_lines(app, blk, stream_inner_w);
                                    } else if (blk->kind == FLY_BLK_PROSE) {
                                        emit_markdown_block(app, blk->id, blk->text, blk->len, stream_inner_w);
                                    } else if (blk->kind == FLY_BLK_USER) {
                                        emit_wrapped_text_sel(app, blk->id, 0, blk->text, blk->len, FLY_FONT_MONO, 14, fminf(stream_inner_w - 8.0f, FLY_PROSE_W), text_hi);
                                    } else {
                                        emit_wrapped_text_sel(app, blk->id, 0, blk->text, blk->len, FLY_FONT_UI, 14, fminf(stream_inner_w, FLY_PROSE_W), text_hi);
                                    }
                                }
                                if (hide_title && blk->text && blk->len > 0) {
                                    CLAY({
                                        .layout = {
                                            .layoutDirection = CLAY_LEFT_TO_RIGHT,
                                            .sizing = { CLAY_SIZING_FIT(0), CLAY_SIZING_FIT(0) },
                                            .padding = { 0, 0, 4, 0 },
                                            .childGap = 4,
                                            .childAlignment = { .y = CLAY_ALIGN_Y_CENTER },
                                        },
                                    }) {
                                        CLAY({
                                            .id = CLAY_IDI("CopyBtn", blk->id),
                                            .layout = { .layoutDirection = CLAY_LEFT_TO_RIGHT, .childGap = 4, .childAlignment = { .y = CLAY_ALIGN_Y_CENTER }, .padding = { 6, 6, 2, 2 } },
                                            .backgroundColor = Clay_Hovered() ? card_hi : (Clay_Color){ 0, 0, 0, 0 },
                                            .cornerRadius = CLAY_CORNER_RADIUS(4),
                                        }) {
                                            emit_ui_icon(app, FLY_ICON_COPY, 11.0f, Clay_Hovered() ? text_hi : text_dim);
                                            CLAY_TEXT(CLAY_STRING("Copy"), CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 11, .textColor = Clay_Hovered() ? text_hi : text_dim }));
                                        }
                                        if (blk->kind == FLY_BLK_USER) {
                                            CLAY({
                                                .id = CLAY_IDI("RegenUserBtn", blk->id),
                                                .layout = { .padding = { 6, 6, 2, 2 } },
                                                .backgroundColor = Clay_Hovered() ? card_hi : (Clay_Color){ 0, 0, 0, 0 },
                                                .cornerRadius = CLAY_CORNER_RADIUS(4),
                                            }) {
                                                CLAY_TEXT(CLAY_STRING("Retry"), CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 11, .textColor = Clay_Hovered() ? accent : text_dim }));
                                            }
                                        }
                                        if (blk->fav_id > 0) {
                                            CLAY({
                                                .id = CLAY_IDI("FavBtn", blk->id),
                                                .layout = { .layoutDirection = CLAY_LEFT_TO_RIGHT, .childGap = 3, .childAlignment = { .y = CLAY_ALIGN_Y_CENTER }, .padding = { 6, 6, 2, 2 } },
                                                .backgroundColor = accent_bg,
                                                .cornerRadius = CLAY_CORNER_RADIUS(4),
                                            }) {
                                                emit_ui_icon(app, FLY_ICON_STAR_FILL, 10.0f, accent);
                                                CLAY_TEXT(CLAY_STRING("Fav"), CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 11, .textColor = accent }));
                                            }
                                        }
                                        CLAY({
                                            .id = CLAY_IDI("BlockMoreBtn", blk->id),
                                            .layout = { .padding = { 6, 6, 2, 2 } },
                                            .backgroundColor = Clay_Hovered() ? card_hi : (Clay_Color){ 0, 0, 0, 0 },
                                            .cornerRadius = CLAY_CORNER_RADIUS(4),
                                        }) {
                                            CLAY_TEXT(CLAY_STRING("..."), CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 11, .textColor = Clay_Hovered() ? text_hi : text_dim }));
                                        }
                                    }
                                }
                            }
                        }
                        float cpad = stream_clear_pad(app, stream_h);
                        if (cpad > 0.0f) CLAY({ .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(cpad) } } }) {}
                        else app->stream_clear_at = 0;
                    }
                }

                if (jump_latest_visible(app)) {
                    CLAY({
                        .id = CLAY_ID("JumpLatest"),
                        .layout = { .padding = { 12, 12, 7, 7 } },
                        .backgroundColor = Clay_Hovered() ? accent_bg : card_hi,
                        .cornerRadius = CLAY_CORNER_RADIUS(14),
                        .border = { .color = accent, .width = { 1, 1, 1, 1, 0 } },
                        .floating = {
                            .attachTo = CLAY_ATTACH_TO_ELEMENT_WITH_ID,
                            .parentId = CLAY_ID("Stream").id,
                            .attachPoints = { .element = CLAY_ATTACH_POINT_CENTER_BOTTOM, .parent = CLAY_ATTACH_POINT_CENTER_BOTTOM },
                            .offset = { 0, -8 },
                            .zIndex = 20,
                        },
                    }) {
                        CLAY_TEXT(CLAY_STRING("Jump to latest"),
                                  CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI_BOLD, .fontSize = 13, .textColor = accent }));
                    }
                }

                /* --- Pending Multimodal Image Attachments Strip --- */
                if (app->pending_img_count > 0) {
                    CLAY({
                        .layout = {
                            .layoutDirection = CLAY_LEFT_TO_RIGHT,
                            .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) },
                            .childGap = 8,
                            .padding = { 2, 2, 2, 4 },
                        },
                    }) {
                        for (size_t pi = 0; pi < app->pending_img_count; pi++) {
                            CLAY({
                                .id = CLAY_IDI("PendingImgChip", (uint32_t)pi),
                                .layout = { .layoutDirection = CLAY_LEFT_TO_RIGHT, .childGap = 6, .childAlignment = { .y = CLAY_ALIGN_Y_CENTER }, .padding = { 8, 8, 3, 3 } },
                                .backgroundColor = accent_bg,
                                .cornerRadius = CLAY_CORNER_RADIUS(6),
                                .border = { .color = accent, .width = { 1, 1, 1, 1, 0 } },
                            }) {
                                CLAY_TEXT(str_arena_cstr(&app->sarena, app->pending_img_names[pi]),
                                          CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = text_hi }));
                                emit_ui_icon(app, FLY_ICON_CLOSE, 10.0f, text_dim);
                            }
                        }
                    }
                }

                /* --- Branch-Edit Indicator Chip (dismissible) --- */
                if (app->edit_fork_text[0] != '\0') {
                    CLAY({
                        .layout = {
                            .layoutDirection = CLAY_LEFT_TO_RIGHT,
                            .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) },
                            .childGap = 8,
                            .padding = { 2, 2, 2, 2 },
                            .childAlignment = { .y = CLAY_ALIGN_Y_CENTER },
                        },
                    }) {
                        CLAY({
                            .id = CLAY_ID("BranchEditChip"),
                            .layout = { .layoutDirection = CLAY_LEFT_TO_RIGHT, .childGap = 6, .padding = { 8, 8, 3, 3 }, .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } },
                            .backgroundColor = accent_bg,
                            .cornerRadius = CLAY_CORNER_RADIUS(5),
                        }) {
                            CLAY_TEXT(CLAY_STRING("Branching before turn — Enter forks · Esc cancels"),
                                      CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = accent }));
                            emit_ui_icon(app, FLY_ICON_CLOSE, 9.0f, accent);
                        }
                    }
                }

                /* --- Queued Follow-Up Prompts Strip --- */
                if (app->prompt_queue_len > 0) {
                    CLAY({
                        .layout = {
                            .layoutDirection = CLAY_LEFT_TO_RIGHT,
                            .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) },
                            .childGap = 8,
                            .padding = { 2, 2, 2, 2 },
                            .childAlignment = { .y = CLAY_ALIGN_Y_CENTER },
                        },
                    }) {
                        char qhdr[32];
                        snprintf(qhdr, sizeof(qhdr), "Queued (%zu):", app->prompt_queue_len);
                        CLAY_TEXT(str_arena_cstr(&app->sarena, qhdr),
                                  CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = text_dim }));
                        for (size_t qi = 0; qi < app->prompt_queue_len && qi < 4; qi++) {
                            char qsnip[48];
                            snprintf(qsnip, sizeof(qsnip), "%.32s%s", app->prompt_queue[qi], strlen(app->prompt_queue[qi]) > 32 ? "..." : "");
                            CLAY({
                                .id = CLAY_IDI("QueueChip", (uint32_t)qi),
                                .layout = { .layoutDirection = CLAY_LEFT_TO_RIGHT, .childGap = 5, .padding = { 7, 7, 2, 2 }, .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } },
                                .backgroundColor = card,
                                .cornerRadius = CLAY_CORNER_RADIUS(5),
                            }) {
                                CLAY_TEXT(str_arena_cstr(&app->sarena, qsnip),
                                          CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = text_dim }));
                                emit_ui_icon(app, FLY_ICON_CLOSE, 9.0f, text_dim);
                            }
                        }
                    }
                }

                /* --- Unified Rounded Composer Card --- */
                bool agent_live = active_agent_running(app);
                CLAY({
                    .id = CLAY_ID("ComposerRow"),
                    .layout = {
                        .layoutDirection = CLAY_TOP_TO_BOTTOM,
                        .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(composer_row_h) },
                        .childGap = 0,
                    },
                    .backgroundColor = app->theme_is_light ? bg : card,
                    .cornerRadius = CLAY_CORNER_RADIUS(14),
                    .border = { .color = app->focus == FOCUS_COMPOSER ? (Clay_Color){ accent.r, accent.g, accent.b, 150 } : border, .width = { 1, 1, 1, 1, 0 } },
                }) {
                    CLAY({
                        .id = CLAY_ID("ComposerBox"),
                        .layout = {
                            .layoutDirection = CLAY_TOP_TO_BOTTOM,
                            .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(composer_h) },
                            .padding = { (uint16_t)FLY_COMPOSER_PAD_X, 14, 7, 7 },
                            .childAlignment = { .y = composer_multiline ? CLAY_ALIGN_Y_TOP : CLAY_ALIGN_Y_CENTER },
                        },
                        .clip = { .vertical = true, .childOffset = { 0.0f, -app->composer_scroll_y } },
                    }) {
                        bool shell = app->input_buf[0] == '!';
                        CLAY({
                            .floating = {
                                .attachTo = CLAY_ATTACH_TO_PARENT,
                                .attachPoints = { .element = CLAY_ATTACH_POINT_LEFT_TOP, .parent = CLAY_ATTACH_POINT_LEFT_TOP },
                                .offset = { 11, 8 },
                                .pointerCaptureMode = CLAY_POINTER_CAPTURE_MODE_PASSTHROUGH,
                            },
                        }) {
                            CLAY_TEXT(str_arena_cstr(&app->sarena, shell ? "$" : ">"),
                                      CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 14, .textColor = shell ? amber : text_dim }));
                        }
                        if (app->input_len == 0 && app->ime_preedit[0] == '\0') {
                            const char *ph = app->shell_running ? "Running. Ctrl+C stops it"
                                           : app->compacting ? "Compacting. Enter queues your message for when it's done"
                                           : app->is_streaming ? "Enter steers this reply. Queue sends it afterwards"
                                           : agent_live ? "Enter queues this for when the pane finishes"
                                           : "Ask fly anything, / for commands, ! to run a shell command";
                            CLAY_TEXT(str_arena_cstr(&app->sarena, ph),
                                      CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI, .fontSize = 14, .textColor = text_dim }));
                        } else {
                            static char composed[FLY_COMPOSER_MAX + 260]; /* UI thread only */
                            size_t pre = app->input_caret <= app->input_len ? app->input_caret : app->input_len;
                            size_t n = 0;
                            if (pre > 0) { memcpy(composed + n, app->input_buf, pre); n += pre; }
                            if (app->ime_preedit[0]) {
                                size_t pl = strlen(app->ime_preedit);
                                if (n + pl + 3 < sizeof(composed)) {
                                    composed[n++] = '[';
                                    memcpy(composed + n, app->ime_preedit, pl); n += pl;
                                    composed[n++] = ']';
                                }
                            }
                            size_t post = app->input_len - pre;
                            if (post > 0 && n + post < sizeof(composed)) {
                                memcpy(composed + n, app->input_buf + pre, post); n += post;
                            }
                            composed[n] = '\0';
                            emit_wrapped_text(app, composed, n, FLY_FONT_MONO, 14, composer_wrap_width(app), text_hi);
                            float ghost_x = app->ghost[0] ? fly_text_caret_x(fly_text_shape(&app->te, app->input_buf, app->input_len, FLY_FONT_MONO, 14), app->input_len) : 0.0f;
                            float ghost_w = composer_wrap_width(app) - ghost_x;
                            if (app->ghost[0] && !composer_multiline && ghost_w > 8.0f) {
                                CLAY({
                                    .id = CLAY_ID("ComposerGhost"),
                                    .layout = { .sizing = { CLAY_SIZING_FIXED(ghost_w), CLAY_SIZING_FIT(0) } },
                                    .floating = {
                                        .attachTo = CLAY_ATTACH_TO_PARENT,
                                        .attachPoints = { .element = CLAY_ATTACH_POINT_LEFT_CENTER, .parent = CLAY_ATTACH_POINT_LEFT_CENTER },
                                        .offset = { FLY_COMPOSER_PAD_X + ghost_x, 0 },
                                        .pointerCaptureMode = CLAY_POINTER_CAPTURE_MODE_PASSTHROUGH,
                                    },
                                    .clip = { .horizontal = true },
                                }) {
                                    CLAY_TEXT(str_arena_cstr(&app->sarena, app->ghost),
                                              CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 14, .textColor = text_dim, .wrapMode = CLAY_TEXT_WRAP_NONE }));
                                }
                            }
                        }
                    }

                    /* Inline controls row inside composer card */
                    CLAY({
                        .layout = {
                            .layoutDirection = CLAY_LEFT_TO_RIGHT,
                            .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(34) },
                            .padding = { 10, 8, 2, 6 },
                            .childGap = 4,
                            .childAlignment = { .y = CLAY_ALIGN_Y_CENTER },
                        },
                    }) {
                        CLAY({
                            .id = CLAY_ID("ModePill"),
                            .layout = { .padding = { 7, 7, 3, 3 }, .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } },
                            .backgroundColor = Clay_Hovered() ? card_hi : (Clay_Color){ 0, 0, 0, 0 },
                            .cornerRadius = CLAY_CORNER_RADIUS(6),
                        }) {
                            CLAY_TEXT(str_arena_cstr(&app->sarena, tool_mode_name(app->rt->tool_mode)),
                                      CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI_BOLD, .fontSize = 12, .textColor = text_hi }));
                        }
                        CLAY({
                            .id = CLAY_ID("ModelPill"),
                            .layout = { .padding = { 7, 7, 3, 3 }, .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } },
                            .backgroundColor = app->show_models ? accent_bg : (Clay_Hovered() ? card_hi : (Clay_Color){ 0, 0, 0, 0 }),
                            .cornerRadius = CLAY_CORNER_RADIUS(6),
                        }) {
                            CLAY_TEXT(str_arena_cstr(&app->sarena, model_pill),
                                      CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI, .fontSize = 12, .textColor = app->show_models ? accent : text_dim }));
                        }
                        CLAY({
                            .id = CLAY_ID("ThinkPill"),
                            .layout = { .padding = { 6, 6, 3, 3 }, .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } },
                            .backgroundColor = Clay_Hovered() ? card_hi : (Clay_Color){ 0, 0, 0, 0 },
                            .cornerRadius = CLAY_CORNER_RADIUS(6),
                        }) {
                            CLAY_TEXT(str_arena_cstr(&app->sarena, app->thinking_label),
                                      CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI, .fontSize = 12, .textColor = text_dim }));
                        }
                        CLAY({ .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(1) } } }) {}
                        if (app->is_streaming) {
                            CLAY({
                                .id = CLAY_ID("QueueBtn"),
                                .layout = {
                                    .sizing = { CLAY_SIZING_FIXED(54), CLAY_SIZING_FIXED(26) },
                                    .childAlignment = { .x = CLAY_ALIGN_X_CENTER, .y = CLAY_ALIGN_Y_CENTER },
                                },
                                .backgroundColor = Clay_Hovered() ? card_hi : card,
                                .cornerRadius = CLAY_CORNER_RADIUS(6),
                            }) {
                                CLAY_TEXT(CLAY_STRING("Queue"),
                                          CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI, .fontSize = 11, .textColor = accent }));
                            }
                        }
                        CLAY({
                            .id = CLAY_ID("SendStopBtn"),
                            .layout = {
                                .sizing = { CLAY_SIZING_FIXED(agent_live ? 52.0f : 28.0f), CLAY_SIZING_FIXED(26) },
                                .childAlignment = { .x = CLAY_ALIGN_X_CENTER, .y = CLAY_ALIGN_Y_CENTER },
                            },
                            .backgroundColor = agent_live ? err_bg : (app->input_len > 0 ? accent : card_hi),
                            .cornerRadius = CLAY_CORNER_RADIUS(7),
                        }) {
                            if (agent_live) {
                                CLAY_TEXT(CLAY_STRING("Stop"),
                                          CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI_BOLD, .fontSize = 11, .textColor = red }));
                            } else {
                                Clay_Color icon_c = (app->input_len > 0)
                                    ? (app->theme_is_light ? (Clay_Color){ 255, 255, 255, 255 } : bg)
                                    : text_dim;
                                emit_ui_icon(app, FLY_ICON_ARROW_UP, 14.0f, icon_c);
                            }
                        }
                    }
                }
            }

            gui_draw_drawer_panel(app, &app->th, body_h);

            if (app->show_sidebar) emit_split_grip(app, CLAY_ID("Sidebar"), CLAY_ATTACH_POINT_RIGHT_CENTER, (Clay_Vector2){ 0, 0 }, false);
            if (app->show_drawer && !app->drawer_max) emit_split_grip(app, CLAY_ID("ArtifactDrawer"), CLAY_ATTACH_POINT_LEFT_CENTER, (Clay_Vector2){ 0, 0 }, false);
            if (app->grid_2x2 && !app->show_favorites && !(app->show_drawer && app->drawer_max)) {
                for (uint32_t g = 0; g < 4; g++) {
                    if (g != 1) emit_split_grip(app, CLAY_IDI("GridPane", g == 3 ? 1 : g), g == 3 ? CLAY_ATTACH_POINT_CENTER_BOTTOM : CLAY_ATTACH_POINT_RIGHT_CENTER,
                                                g == 3 ? (Clay_Vector2){ 0, PANE_GAP * 0.5f } : (Clay_Vector2){ PANE_GAP * 0.5f, 0 }, g == 3);
                }
                emit_split_grip(app, CLAY_IDI("GridPane", 0), CLAY_ATTACH_POINT_CENTER_BOTTOM, (Clay_Vector2){ 0, PANE_GAP * 0.5f }, true);
            }
        }

        /* --- Bottom Status Footer (Left: Workspace & Git | Right: Model, Think, Context, Status) --- */
        CLAY({
            .id = CLAY_ID("FooterBar"),
            .layout = {
                .layoutDirection = CLAY_LEFT_TO_RIGHT,
                .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(24) },
                .padding = { 10, 10, 0, 0 },
                .childGap = 8,
                .childAlignment = { .y = CLAY_ALIGN_Y_CENTER },
            },
            .backgroundColor = bg,
        }) {
            /* Left: clickable CWD + Git status */
            {
                char cwd_lbl[160] = "/";
                const char *cwd = (app->rt && app->rt->cwd[0]) ? app->rt->cwd : "/";
                const char *home = getenv("HOME");
                if (home && home[0] && strncmp(cwd, home, strlen(home)) == 0) {
                    snprintf(cwd_lbl, sizeof(cwd_lbl), "~%s", cwd + strlen(home));
                } else {
                    snprintf(cwd_lbl, sizeof(cwd_lbl), "%s", cwd);
                }
                size_t cl = strlen(cwd_lbl);
                if (cl > 42) {
                    char short_cwd[64];
                    snprintf(short_cwd, sizeof(short_cwd), "...%s", cwd_lbl + cl - 38);
                    snprintf(cwd_lbl, sizeof(cwd_lbl), "%s", short_cwd);
                }
                CLAY({
                    .id = CLAY_ID("FooterCwd"),
                    .layout = { .layoutDirection = CLAY_LEFT_TO_RIGHT, .childGap = 6, .padding = { 8, 8, 4, 4 }, .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } },
                    .backgroundColor = Clay_Hovered() ? card_hi : (Clay_Color){ 0, 0, 0, 0 },
                    .cornerRadius = CLAY_CORNER_RADIUS(5),
                }) {
                    emit_ui_icon(app, FLY_ICON_FOLDER, 12.0f, text_dim);
                    char fcwd[200];
                    if (app->rt && app->rt->workspace.id[0]) {
                        snprintf(fcwd, sizeof(fcwd), "%s · %s", app->rt->workspace.name, cwd_lbl);
                    } else {
                        snprintf(fcwd, sizeof(fcwd), "%s", cwd_lbl);
                    }
                    CLAY_TEXT(str_arena_cstr(&app->sarena, fcwd),
                              CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = app->rt && app->rt->workspace.id[0] ? accent : text_dim }));
                }
            }
            {
                char git_lbl[96];
                bool dirty_git = false;
                if (app->git_changes.is_repo && app->git_changes.branch[0]) {
                    dirty_git = (app->git_changes.unstaged_len > 0 || app->git_changes.staged_len > 0 || app->git_changes.untracked_count > 0);
                    if (dirty_git) {
                        snprintf(git_lbl, sizeof(git_lbl), "%s, uncommitted changes", app->git_changes.branch);
                    } else {
                        snprintf(git_lbl, sizeof(git_lbl), "%s", app->git_changes.branch);
                    }
                } else if (app->changes_loading) {
                    snprintf(git_lbl, sizeof(git_lbl), "Checking git");
                } else {
                    snprintf(git_lbl, sizeof(git_lbl), "No git");
                }
                CLAY({
                    .id = CLAY_ID("FooterGit"),
                    .layout = { .padding = { 7, 7, 3, 3 }, .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } },
                    .backgroundColor = (app->show_drawer && app->drawer_mode == 2) ? accent_bg : (Clay_Hovered() ? card_hi : (Clay_Color){ 0, 0, 0, 0 }),
                    .cornerRadius = CLAY_CORNER_RADIUS(4),
                }) {
                    CLAY_TEXT(str_arena_cstr(&app->sarena, git_lbl),
                              CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = dirty_git ? amber : text_dim }));
                }
            }

            CLAY({ .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(1) } } }) {}

            /* Right: Context/Cost & Status readout (Model/Mode/Think now live inside Composer) */
            {
                uint64_t est = app->ctx_tokens;
                uint32_t win = app->rt->agent.config.model.context_window > 0 ? app->rt->agent.config.model.context_window : 200000u;
                double pct = ((double)est / (double)win) * 100.0;
                char clbl[80];
                const fly_usage_t *su = &app->rt->session_usage;
                double cost = 0.0;
                if (fly_usage_cost(app->rt->model_buf, su, &cost) && cost > 0.0) {
                    snprintf(clbl, sizeof(clbl), "context %.0f%% · %s$%.2f", pct, su->cost.total > 0.0 ? "" : "~", cost);
                } else if (est >= 1000u) {
                    snprintf(clbl, sizeof(clbl), "context %.0f%% · %.1fk", pct, (double)est / 1000.0);
                } else {
                    snprintf(clbl, sizeof(clbl), "context %.0f%% · %llu", pct, (unsigned long long)est);
                }
                if (su->cache_read > 0) {
                    size_t cn = strlen(clbl);
                    snprintf(clbl + cn, sizeof(clbl) - cn, " · %.0f%% cached", 100.0 * (double)su->cache_read / (double)(su->input + su->cache_read + su->cache_write));
                }
                Clay_Color cc = (pct >= 85.0) ? red : ((pct >= 70.0) ? amber : text_dim);
                CLAY({
                    .id = CLAY_ID("CtxPill"),
                    .layout = { .padding = { 8, 8, 4, 4 }, .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } },
                    .backgroundColor = Clay_Hovered() ? card_hi : (Clay_Color){ 0, 0, 0, 0 },
                    .cornerRadius = CLAY_CORNER_RADIUS(5),
                }) {
                    CLAY_TEXT(str_arena_cstr(&app->sarena, clbl),
                              CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = cc }));
                }
            }
            {
                char sp_lbl[64];
                if (app->is_streaming && app->stream_start_ms > 0) {
                    uint64_t el_ms = fly_now_ms() - app->stream_start_ms;
                    double sec = (double)el_ms / 1000.0;
                    if (app->shell_running) {
                        snprintf(sp_lbl, sizeof(sp_lbl), "Running %.1fs, Ctrl+C stops", sec);
                    } else if (app->compacting) {
                        snprintf(sp_lbl, sizeof(sp_lbl), "Compacting %.1fs, Esc stops", sec);
                    } else if (sec >= 0.4 && app->stream_chars > 0) {
                        double tps = ((double)app->stream_chars * 0.25) / sec;
                        snprintf(sp_lbl, sizeof(sp_lbl), "%.1fs · %.0f tok/s", sec, tps);
                    } else {
                        snprintf(sp_lbl, sizeof(sp_lbl), "Working %.1fs", sec);
                    }
                } else {
                    snprintf(sp_lbl, sizeof(sp_lbl), "%s", app->is_streaming ? "Working" : (app->status_msg[0] ? app->status_msg : "Ready"));
                }
                CLAY({
                    .layout = { .padding = { 8, 8, 3, 3 }, .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } },
                    .backgroundColor = app->is_streaming ? accent_bg : (Clay_Color){ 0, 0, 0, 0 },
                    .cornerRadius = CLAY_CORNER_RADIUS(5),
                }) {
                    CLAY_TEXT(str_arena_cstr(&app->sarena, sp_lbl),
                              CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = app->is_streaming ? accent : status_color(&app->th, app->status_msg) }));
                }
            }
        }

        /* --- Top bar overflow menu --- */
        if (app->show_more) {
            char tour_lbl[32], fav_lbl[32];
            size_t tdone = fly_tour_done_count(app->tour_done_mask), ttot = fly_tour_step_count();
            snprintf(tour_lbl, sizeof(tour_lbl), "%zu/%zu", tdone, ttot);
            snprintf(fav_lbl, sizeof(fav_lbl), "%zu", app->favorite_count);
            const struct { Clay_ElementId id; fly_ui_icon_id_t icon; const char *label, *hint; } k_more[] = {
                { CLAY_ID("PaletteBtn"),   FLY_ICON_MORE,     "Commands and sessions", FLY_MOD_LABEL "+K" },
                { CLAY_ID("DrawerToggle"), FLY_ICON_PIN,      "Pinned",                "" },
                { CLAY_ID("FavsBtn"),      FLY_ICON_STAR,     "Favorites",             fav_lbl },
                { CLAY_ID("TourBtn"),      FLY_ICON_COMPASS,  "Tour",                  tour_lbl },
                { CLAY_ID("ConfigBtn"),    FLY_ICON_SETTINGS, "Settings",              "" },
            };
            CLAY({
                .id = CLAY_ID("MoreMenu"),
                .layout = { .layoutDirection = CLAY_TOP_TO_BOTTOM, .sizing = { CLAY_SIZING_FIXED(280), CLAY_SIZING_FIT(0) }, .padding = { 6, 6, 6, 6 }, .childGap = 2 },
                .backgroundColor = card,
                .cornerRadius = CLAY_CORNER_RADIUS(10),
                .border = { .color = border, .width = { 1, 1, 1, 1, 0 } },
                .floating = {
                    .attachTo = CLAY_ATTACH_TO_ELEMENT_WITH_ID,
                    .parentId = CLAY_ID("MoreBtn").id,
                    .attachPoints = { .element = CLAY_ATTACH_POINT_RIGHT_TOP, .parent = CLAY_ATTACH_POINT_RIGHT_BOTTOM },
                    .offset = { 0, 4 },
                    .zIndex = 97,
                },
            }) {
                for (size_t i = 0; i < sizeof(k_more) / sizeof(k_more[0]); i++) {
                    CLAY({
                        .id = k_more[i].id,
                        .layout = { .layoutDirection = CLAY_LEFT_TO_RIGHT, .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0) }, .padding = { 10, 10, 8, 8 }, .childGap = 9, .childAlignment = { .y = CLAY_ALIGN_Y_CENTER } },
                        .backgroundColor = Clay_Hovered() ? accent_bg : (Clay_Color){ 0, 0, 0, 0 },
                        .cornerRadius = CLAY_CORNER_RADIUS(6),
                    }) {
                        emit_ui_icon(app, k_more[i].icon, 14.0f, text_dim);
                        CLAY_TEXT(str_arena_cstr(&app->sarena, k_more[i].label), CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_UI, .fontSize = 13, .textColor = text_hi, .wrapMode = CLAY_TEXT_WRAP_NONE }));
                        CLAY({ .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(1) } } }) {}
                        CLAY_TEXT(str_arena_cstr(&app->sarena, k_more[i].hint), CLAY_TEXT_CONFIG({ .fontId = FLY_FONT_MONO, .fontSize = 12, .textColor = text_dim }));
                    }
                }
            }
        }

        gui_draw_overlays(app, &app->th, stream_inner_w);
    }

    return Clay_EndLayout();
}

/* ------------------------------------------------------------------------- */
/* Text editing helpers (Indic grapheme-cluster safe).                       */
/* ------------------------------------------------------------------------- */

typedef struct edit_field {
    char   *buf;
    size_t *len;
    size_t *caret;
    size_t  cap;
    bool    multiline;
} edit_field_t;

static edit_field_t active_edit_field(gui_app_t *app) {
    if (app->show_rename)
        return (edit_field_t){ app->rename_buf, &app->rename_len, &app->rename_caret, sizeof(app->rename_buf), false };
    if (app->show_export) {
        if (app->focus == FOCUS_EXP_DIR)
            return (edit_field_t){ app->exp_dir, &app->exp_dir_len, &app->exp_dir_caret, sizeof(app->exp_dir), false };
        return (edit_field_t){ app->exp_name, &app->exp_name_len, &app->exp_name_caret, sizeof(app->exp_name), false };
    }
    if (app->show_models)
        return (edit_field_t){ app->models_filter, &app->models_filter_len, &app->models_filter_caret, sizeof(app->models_filter), false };
    if (app->show_palette)
        return (edit_field_t){ app->palette_buf, &app->palette_len, &app->palette_caret, sizeof(app->palette_buf), false };
    if (focus_is_settings(app)) {
        if (app->focus == FOCUS_CFG_NAME)
            return (edit_field_t){ app->cfg_name, &app->cfg_name_len, &app->cfg_name_caret, sizeof(app->cfg_name), false };
        if (app->focus == FOCUS_CFG_AUX)
            return (edit_field_t){ app->cfg_aux, &app->cfg_aux_len, &app->cfg_aux_caret, sizeof(app->cfg_aux), false };
        if (app->focus == FOCUS_CFG_MCP)
            return (edit_field_t){ app->cfg_mcp_cmd, &app->cfg_mcp_cmd_len, &app->cfg_mcp_cmd_caret, sizeof(app->cfg_mcp_cmd), false };
        if (app->focus == FOCUS_CFG_REM_NAME)
            return (edit_field_t){ app->cfg_rem_name, &app->cfg_rem_name_len, &app->cfg_rem_name_caret, sizeof(app->cfg_rem_name), false };
        if (app->focus == FOCUS_CFG_REM_HOST)
            return (edit_field_t){ app->cfg_rem_host, &app->cfg_rem_host_len, &app->cfg_rem_host_caret, sizeof(app->cfg_rem_host), false };
        if (app->focus == FOCUS_CFG_REM_PORT)
            return (edit_field_t){ app->cfg_rem_port, &app->cfg_rem_port_len, &app->cfg_rem_port_caret, sizeof(app->cfg_rem_port), false };
        if (app->focus == FOCUS_CFG_REM_BIN)
            return (edit_field_t){ app->cfg_rem_bin, &app->cfg_rem_bin_len, &app->cfg_rem_bin_caret, sizeof(app->cfg_rem_bin), false };
        if (app->focus == FOCUS_CFG_URL)
            return (edit_field_t){ app->cfg_url, &app->cfg_url_len, &app->cfg_url_caret, sizeof(app->cfg_url), false };
        if (app->focus == FOCUS_CFG_KEY)
            return (edit_field_t){ app->cfg_key, &app->cfg_key_len, &app->cfg_key_caret, sizeof(app->cfg_key), false };
        return (edit_field_t){ app->cfg_model, &app->cfg_model_len, &app->cfg_model_caret, sizeof(app->cfg_model), false };
    }
    if (app->focus == FOCUS_FIND)
        return (edit_field_t){ app->find.query, &app->find.query_len, &app->find.query_caret, sizeof(app->find.query), false };
    if (app->focus == FOCUS_GIT_COMMIT)
        return (edit_field_t){ app->git_commit_buf, &app->git_commit_len, &app->git_commit_caret, sizeof(app->git_commit_buf), false };
    return (edit_field_t){ app->input_buf, &app->input_len, &app->input_caret, sizeof(app->input_buf), true };
}

static void input_sel_clear(gui_app_t *app) {
    app->input_sel_active = false;
    app->input_sel_anchor = 0;
}

static bool input_sel_range(const gui_app_t *app, const edit_field_t *f, size_t *out_s0, size_t *out_s1) {
    if (!app->input_sel_active || app->input_sel_focus != app->focus) return false;
    size_t a = app->input_sel_anchor <= *f->len ? app->input_sel_anchor : *f->len;
    size_t b = *f->caret <= *f->len ? *f->caret : *f->len;
    if (a == b) return false;
    *out_s0 = a < b ? a : b;
    *out_s1 = a > b ? a : b;
    return true;
}

static bool is_word_sep(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
           c == '/' || c == '\\' || c == '.' || c == ',' || c == ';' ||
           c == ':' || c == '(' || c == ')' || c == '[' || c == ']' ||
           c == '{' || c == '}' || c == '\'' || c == '"' || c == '-' || c == '=';
}

static size_t line_start_pos(const char *buf, size_t pos) {
    while (pos > 0 && buf[pos - 1] != '\n') pos--;
    return pos;
}

static size_t line_end_pos(const char *buf, size_t len, size_t pos) {
    while (pos < len && buf[pos] != '\n') pos++;
    return pos;
}

static size_t utf8_prev_word(const char *buf, size_t len, size_t pos) {
    while (pos > 0 && is_word_sep((unsigned char)buf[pos - 1])) {
        pos = fly_utf8_prev_cluster(buf, len, pos);
    }
    while (pos > 0 && !is_word_sep((unsigned char)buf[pos - 1])) {
        pos = fly_utf8_prev_cluster(buf, len, pos);
    }
    return pos;
}

static size_t utf8_next_word(const char *buf, size_t len, size_t pos) {
    while (pos < len && is_word_sep((unsigned char)buf[pos])) {
        pos = fly_utf8_next_cluster(buf, len, pos);
    }
    while (pos < len && !is_word_sep((unsigned char)buf[pos])) {
        pos = fly_utf8_next_cluster(buf, len, pos);
    }
    return pos;
}

static void delete_byte_range(gui_app_t *app, const edit_field_t *f, size_t s0, size_t s1, bool save_kill) {
    if (s0 > *f->len) s0 = *f->len;
    if (s1 > *f->len) s1 = *f->len;
    if (s1 <= s0) return;
    size_t dn = s1 - s0;
    if (save_kill && app) {
        size_t kn = dn < sizeof(app->kill_buf) - 1 ? dn : sizeof(app->kill_buf) - 1;
        memcpy(app->kill_buf, f->buf + s0, kn);
        app->kill_buf[kn] = '\0';
        app->kill_len = kn;
    }
    memmove(f->buf + s0, f->buf + s1, *f->len - s1);
    *f->len -= dn;
    *f->caret = s0;
    f->buf[*f->len] = '\0';
}

static bool delete_active_input_sel(gui_app_t *app, const edit_field_t *f, bool save_kill) {
    size_t s0 = 0, s1 = 0;
    if (!input_sel_range(app, f, &s0, &s1)) return false;
    delete_byte_range(app, f, s0, s1, save_kill);
    input_sel_clear(app);
    return true;
}

static bool move_caret_vertical(gui_app_t *app, const edit_field_t *f, int dir) {
    if (!f->multiline || *f->len == 0) return false;
    float max_w = composer_wrap_width(app);
    fly_wrapped_line_t *lines = nullptr;
    size_t count = 0;
    fly_text_wrap(&app->te, f->buf, *f->len, FLY_FONT_MONO, 14, max_w, &lines, &count);
    if (count <= 1) { free(lines); return false; }

    size_t row = 0;
    for (size_t i = 0; i < count; i++) {
        if (*f->caret >= lines[i].start && *f->caret <= lines[i].end) { row = i; break; }
        if (*f->caret > lines[i].end) row = i;
    }
    if ((dir < 0 && row == 0) || (dir > 0 && row + 1 >= count)) {
        free(lines);
        return false;
    }

    size_t cur_s = lines[row].start, cur_e = lines[row].end;
    const fly_shaped_line_t *csl = fly_text_shape(&app->te, f->buf + cur_s, cur_e - cur_s, FLY_FONT_MONO, 14);
    size_t rel = (*f->caret >= cur_s) ? (*f->caret - cur_s) : 0;
    if (rel > cur_e - cur_s) rel = cur_e - cur_s;
    float cur_x = fly_text_caret_x(csl, rel);

    size_t tgt = (size_t)((int)row + dir);
    size_t ts = lines[tgt].start, te = lines[tgt].end;
    size_t tlen = te - ts;
    size_t new_rel = 0;
    if (tlen > 0) {
        const fly_shaped_line_t *tsl = fly_text_shape(&app->te, f->buf + ts, tlen, FLY_FONT_MONO, 14);
        new_rel = fly_text_hit_test(tsl, f->buf + ts, tlen, cur_x);
    }
    *f->caret = ts + new_rel;
    free(lines);
    return true;
}

static void insert_utf8_at_caret(char *buf, size_t *len, size_t *caret, size_t cap, const char *add) {
    size_t alen = strlen(add);
    if (*len + alen >= cap - 1) return;
    memmove(buf + *caret + alen, buf + *caret, *len - *caret);
    memcpy(buf + *caret, add, alen);
    *len += alen;
    *caret += alen;
    buf[*len] = '\0';
}

static void delete_cluster_before_caret(char *buf, size_t *len, size_t *caret) {
    if (*caret == 0) return;
    size_t prev = fly_utf8_prev_cluster(buf, *len, *caret);
    memmove(buf + prev, buf + *caret, *len - *caret);
    *len -= (*caret - prev);
    *caret = prev;
    buf[*len] = '\0';
}

static void delete_cluster_after_caret(char *buf, size_t *len, size_t *caret) {
    if (*caret >= *len) return;
    size_t next = fly_utf8_next_cluster(buf, *len, *caret);
    memmove(buf + *caret, buf + next, *len - next);
    *len -= (next - *caret);
    buf[*len] = '\0';
}

/* Replace the selection with `add`, or change nothing and say so if it doesn't fit. */
static bool insert_checked(gui_app_t *app, edit_field_t *f, const char *add) {
    size_t s0 = 0, s1 = 0;
    size_t sel = input_sel_range(app, f, &s0, &s1) ? s1 - s0 : 0;
    size_t alen = strlen(add);
    if (*f->len - sel + alen >= f->cap - 1) {
        snprintf(app->status_msg, sizeof(app->status_msg), "Not pasted: %zu KB is over the %zu KB limit",
                 (alen + 1023u) / 1024u, (f->cap + 1023u) / 1024u);
        return false;
    }
    (void)delete_active_input_sel(app, f, false);
    insert_utf8_at_caret(f->buf, f->len, f->caret, f->cap, add);
    return true;
}

static void on_field_mutated(gui_app_t *app) {
    if (app->show_palette) { app->palette_sel = 0; app->palette_top = 0; run_fts_search(app); }
    else if (app->show_models) app->models_sel = 0;
    else if (app->focus == FOCUS_CFG_MODEL || app->focus == FOCUS_CFG_AUX) app->cfg_pick_sel = 0;
    else if (app->focus == FOCUS_FIND) {
        gui_find_scan(&app->find, &app->blocks);
        if (app->find.match_count > 0) app->scroll_to_block_id = app->find.match_ids[app->find.selected];
    }
    else if (app->focus == FOCUS_COMPOSER) {
        app->slash_dismissed = false;
        app->slash_sel = 0;
    }
}

/*
 * Handles common macOS (Cmd) and readline/Emacs (Ctrl/Option) editing chords
 * across all text inputs. Returns true if the key event was consumed.
 */
static bool handle_edit_key(gui_app_t *app, SDL_Keycode key, SDL_Keymod mod) {
    bool cmd   = (mod & SDL_KMOD_GUI) != 0;
    bool ctrl  = (mod & SDL_KMOD_CTRL) != 0;
    bool alt   = (mod & SDL_KMOD_ALT) != 0;
    bool shift = (mod & SDL_KMOD_SHIFT) != 0;
    edit_field_t f = active_edit_field(app);

    /* Select All: Cmd+A (in empty Composer with selected block, selects that block). */
    if (cmd && !ctrl && key == SDLK_A) {
        if (!app->show_palette && app->focus == FOCUS_COMPOSER &&
            *f.len == 0 && app->selected_block_id > 0) {
            const fly_ui_block_t *sb = fly_blocks_find(&app->blocks, app->selected_block_id);
            if (sb && sb->text && sb->len > 0) {
                app->sel_active = true;
                app->sel_block_id = sb->id;
                app->sel_start_byte = 0;
                app->sel_end_byte = sb->len;
                snprintf(app->status_msg, sizeof(app->status_msg), "Selected block (%zu bytes)", sb->len);
                return true;
            }
        }
        app->input_sel_active = (*f.len > 0);
        app->input_sel_focus = app->focus;
        app->input_sel_anchor = 0;
        *f.caret = *f.len;
        return true;
    }

    /* Cut: Cmd+X */
    if (cmd && !ctrl && key == SDLK_X) {
        size_t s0 = 0, s1 = 0;
        if (input_sel_range(app, &f, &s0, &s1)) {
            if (app->focus != FOCUS_CFG_KEY) {
                char *slice = strndup(f.buf + s0, s1 - s0);
                if (slice) { SDL_SetClipboardText(slice); free(slice); }
            }
            delete_byte_range(app, &f, s0, s1, true);
            input_sel_clear(app);
            on_field_mutated(app);
        }
        return true;
    }

    /* Copy: Cmd+C */
    if (cmd && !ctrl && key == SDLK_C) {
        size_t s0 = 0, s1 = 0;
        if (input_sel_range(app, &f, &s0, &s1)) {
            if (app->focus != FOCUS_CFG_KEY) {
                char *slice = strndup(f.buf + s0, s1 - s0);
                if (slice) {
                    SDL_SetClipboardText(slice);
                    free(slice);
                    if (app->focus == FOCUS_COMPOSER) copy_flash_start(app, COPY_FLASH_COMPOSER, 0, 0, 0);
                    snprintf(app->status_msg, sizeof(app->status_msg), "Copied %zu bytes", s1 - s0);
                }
            }
            return true;
        }
        if (app->sel_active && app->sel_start_byte != app->sel_end_byte) {
            const fly_ui_block_t *sb = fly_blocks_find(&app->blocks, app->sel_block_id);
            if (sb && sb->text) {
                size_t b0 = app->sel_start_byte < app->sel_end_byte ? app->sel_start_byte : app->sel_end_byte;
                size_t b1 = app->sel_start_byte > app->sel_end_byte ? app->sel_start_byte : app->sel_end_byte;
                if (b1 > sb->len) b1 = sb->len;
                if (b1 > b0) {
                    char *slice = strndup(sb->text + b0, b1 - b0);
                    if (slice) {
                        SDL_SetClipboardText(slice);
                        free(slice);
                        copy_flash_start(app, COPY_FLASH_SEL, app->sel_block_id, b0, b1);
                        snprintf(app->status_msg, sizeof(app->status_msg), "Copied %zu bytes", b1 - b0);
                    }
                }
            }
            return true;
        }
        if (app->focus == FOCUS_COMPOSER && app->input_len > 0) {
            SDL_SetClipboardText(app->input_buf);
            copy_flash_start(app, COPY_FLASH_COMPOSER, 0, 0, 0);
            snprintf(app->status_msg, sizeof(app->status_msg), "Copied prompt");
            return true;
        }
        if (app->selected_block_id > 0) {
            const fly_ui_block_t *sb = fly_blocks_find(&app->blocks, app->selected_block_id);
            if (sb && sb->text && sb->len > 0) {
                SDL_SetClipboardText(sb->text);
                copy_flash_start(app, COPY_FLASH_BLOCK, app->selected_block_id, 0, 0);
                snprintf(app->status_msg, sizeof(app->status_msg), "Copied block");
            }
        }
        return true;
    }

    /* Paste: Cmd+V or Ctrl+V (prefers clipboard image if present in ComposerBox) */
    if ((cmd || ctrl) && key == SDLK_V) {
        if (app->focus == FOCUS_COMPOSER && paste_clipboard_image(app)) {
            return true;
        }
        char *clip = SDL_GetClipboardText();
        if (clip) {
            bool pasted = insert_checked(app, &f, clip);
            SDL_free(clip);
            if (!pasted) return true;
            on_field_mutated(app);
            if (app->focus == FOCUS_CFG_KEY && app->cfg_key_len > 0 && app->cfg_url_len > 0) {
                start_cfg_models_fetch(app);
            }
        }
        return true;
    }

    /* Yank kill-ring: Ctrl+Y */
    if (ctrl && !cmd && key == SDLK_Y) {
        if (app->kill_len > 0) {
            if (insert_checked(app, &f, app->kill_buf)) on_field_mutated(app);
        }
        return true;
    }

    /* Kill to end of line: Ctrl+K */
    if (ctrl && !cmd && key == SDLK_K) {
        if (!delete_active_input_sel(app, &f, true)) {
            size_t le = line_end_pos(f.buf, *f.len, *f.caret);
            if (le == *f.caret && *f.caret < *f.len && f.buf[*f.caret] == '\n') le++;
            delete_byte_range(app, &f, *f.caret, le, true);
        }
        on_field_mutated(app);
        return true;
    }

    /* Kill to start of line: Ctrl+U or Cmd+Backspace */
    if ((ctrl && !cmd && key == SDLK_U) || (cmd && key == SDLK_BACKSPACE)) {
        if (!delete_active_input_sel(app, &f, true)) {
            size_t ls = line_start_pos(f.buf, *f.caret);
            delete_byte_range(app, &f, ls, *f.caret, true);
        }
        on_field_mutated(app);
        return true;
    }

    /* Delete previous word: Ctrl+W or Option+Backspace */
    if ((ctrl && !cmd && key == SDLK_W) || (alt && key == SDLK_BACKSPACE)) {
        if (!delete_active_input_sel(app, &f, ctrl)) {
            size_t wp = utf8_prev_word(f.buf, *f.len, *f.caret);
            delete_byte_range(app, &f, wp, *f.caret, ctrl);
        }
        on_field_mutated(app);
        return true;
    }

    /* Delete next word: Option+Delete */
    if (alt && key == SDLK_DELETE) {
        if (!delete_active_input_sel(app, &f, false)) {
            size_t wp = utf8_next_word(f.buf, *f.len, *f.caret);
            delete_byte_range(app, &f, *f.caret, wp, false);
        }
        on_field_mutated(app);
        return true;
    }

    /* Clear visible stream: Ctrl+L (when in main workspace) */
    if (ctrl && !cmd && key == SDLK_L && !app->show_palette) {
        clear_stream_view(app);
        return true;
    }

    /* Backspace / Ctrl+H */
    if (key == SDLK_BACKSPACE || (ctrl && !cmd && key == SDLK_H)) {
        if (!delete_active_input_sel(app, &f, false)) {
            delete_cluster_before_caret(f.buf, f.len, f.caret);
        }
        on_field_mutated(app);
        return true;
    }

    /* Forward delete / Ctrl+D */
    if (key == SDLK_DELETE || (ctrl && !cmd && key == SDLK_D)) {
        if (!delete_active_input_sel(app, &f, false)) {
            delete_cluster_after_caret(f.buf, f.len, f.caret);
        }
        on_field_mutated(app);
        return true;
    }

    /* Caret movement helper (handles Shift selection extend & plain collapse). */
    bool is_move = false;
    size_t next_pos = *f.caret;

    if (key == SDLK_HOME || (cmd && key == SDLK_LEFT) || (ctrl && !cmd && key == SDLK_A)) {
        is_move = true;
        next_pos = line_start_pos(f.buf, *f.caret);
    } else if (key == SDLK_END || (cmd && key == SDLK_RIGHT) || (ctrl && !cmd && key == SDLK_E)) {
        is_move = true;
        next_pos = line_end_pos(f.buf, *f.len, *f.caret);
    } else if (cmd && key == SDLK_UP) {
        is_move = true;
        next_pos = 0;
    } else if (cmd && key == SDLK_DOWN) {
        is_move = true;
        next_pos = *f.len;
    } else if (alt && key == SDLK_LEFT) {
        is_move = true;
        next_pos = utf8_prev_word(f.buf, *f.len, *f.caret);
    } else if (alt && key == SDLK_RIGHT) {
        is_move = true;
        next_pos = utf8_next_word(f.buf, *f.len, *f.caret);
    } else if (key == SDLK_LEFT || (ctrl && !cmd && key == SDLK_B)) {
        is_move = true;
        size_t s0 = 0, s1 = 0;
        if (!shift && input_sel_range(app, &f, &s0, &s1)) next_pos = s0;
        else next_pos = fly_utf8_prev_cluster(f.buf, *f.len, *f.caret);
    } else if (key == SDLK_RIGHT || (ctrl && !cmd && key == SDLK_F)) {
        is_move = true;
        size_t s0 = 0, s1 = 0;
        if (!shift && input_sel_range(app, &f, &s0, &s1)) next_pos = s1;
        else next_pos = fly_utf8_next_cluster(f.buf, *f.len, *f.caret);
    }

    if (is_move) {
        if (shift) {
            if (!app->input_sel_active || app->input_sel_focus != app->focus) {
                app->input_sel_active = true;
                app->input_sel_focus = app->focus;
                app->input_sel_anchor = *f.caret;
            }
            *f.caret = next_pos;
            if (*f.caret == app->input_sel_anchor) input_sel_clear(app);
        } else {
            input_sel_clear(app);
            *f.caret = next_pos;
        }
        return true;
    }

    return false;
}

/* Looks up the grey suggestion when a `!` line has changed. It is only ever text on screen until accepted. */
static void ghost_update(gui_app_t *app) {
    const char *in = app->input_buf;
    app->ghost[0] = in[0] == '!' ? app->ghost[0] : '\0';
    if (in[0] != '!') app->ghost_for[0] = '\0';
    if (in[0] != '!' || app->input_caret != app->input_len || app->input_len >= sizeof(app->ghost_for) || strchr(in, '\n') ||
        app->ime_preedit[0] || app->focus != FOCUS_COMPOSER || app->shell_running || !app->rt->store) {
        app->ghost[0] = app->ghost_for[0] = '\0';
        return;
    }
    if (strcmp(in, app->ghost_for) == 0) return;
    snprintf(app->ghost_for, sizeof(app->ghost_for), "%s", in);
    const char *typed = in + 1 + strspn(in + 1, " ");
    char *s = fly_store_history_suggest(app->rt->store, app->rt->cwd, typed, nullptr);
    snprintf(app->ghost, sizeof(app->ghost), "%s", s && strlen(s) < sizeof(app->ghost) ? s + strlen(typed) : "");
    free(s);
}

/* Right, End or Tab takes the whole suggestion, Alt+Right the next word. */
static bool ghost_key(gui_app_t *app, SDL_Keycode key, SDL_Keymod mod) {
    bool cmd = (mod & SDL_KMOD_GUI) != 0, ctrl = (mod & SDL_KMOD_CTRL) != 0, alt = (mod & SDL_KMOD_ALT) != 0;
    if (!app->ghost[0] || app->focus != FOCUS_COMPOSER || (mod & SDL_KMOD_SHIFT) || app->input_sel_active) return false;
    if (app->input_caret != app->input_len || strcmp(app->input_buf, app->ghost_for) != 0) return false;
    if (key != SDLK_RIGHT && key != SDLK_END && key != SDLK_TAB && !(ctrl && !cmd && (key == SDLK_E || key == SDLK_F))) return false;
    size_t n = strlen(app->ghost);
    if (alt && key == SDLK_RIGHT) {
        n = strspn(app->ghost, " ");
        n += strcspn(app->ghost + n, " ");
    }
    app->ghost[n] = '\0';
    insert_utf8_at_caret(app->input_buf, &app->input_len, &app->input_caret, sizeof(app->input_buf), app->ghost);
    app->ghost[0] = '\0';
    on_field_mutated(app);
    return true;
}

/* ------------------------------------------------------------------------- */
/* Entry point called from src/core/cli.c.                                   */
/* ------------------------------------------------------------------------- */

/* Keys people already know from a terminal. */
static bool terminal_key(gui_app_t *app, SDL_Keycode key, SDL_Keymod mod) {
    bool cmd = (mod & SDL_KMOD_GUI) != 0, ctrl = (mod & SDL_KMOD_CTRL) != 0;
    if (key == SDLK_PAGEUP || key == SDLK_PAGEDOWN) {
        Clay_ElementId id = app->grid_2x2 ? CLAY_IDI("PaneBody", (uint32_t)app->grid_active) : CLAY_ID("Stream");
        Clay_ScrollContainerData sc = Clay_GetScrollContainerData(id);
        if (!sc.found || !sc.scrollPosition) return false;
        float page = sc.scrollContainerDimensions.height * 0.9f;
        float min_y = -fmaxf(0.0f, sc.contentDimensions.height - sc.scrollContainerDimensions.height);
        float y = sc.scrollPosition->y + (key == SDLK_PAGEUP ? page : -page);
        sc.scrollPosition->y = fminf(0.0f, fmaxf(min_y, y));
        app->auto_scroll = false;
        if (app->grid_2x2) app->pane_follow[app->grid_active] = scrolled_to_bottom(sc);
        else app->stream_follow = scrolled_to_bottom(sc);
        return true;
    }
    if (cmd && !ctrl && (key == SDLK_EQUALS || key == SDLK_PLUS || key == SDLK_MINUS || key == SDLK_0)) {
        app->zoom = key == SDLK_0 ? 1.0f : zoom_clamp(app->zoom + (key == SDLK_MINUS ? -0.1f : 0.1f));
        g_zoom_save = app->zoom;
        if (app->window) (void)persist_config_toml(app->rt, app->rt->provider_buf, app->rt->model_buf, app->rt->base_url_buf);
        if (app->stream_follow) app->auto_scroll = true;
        snprintf(app->status_msg, sizeof(app->status_msg), "Text size %.0f%%", (double)app->zoom * 100.0);
        return true;
    }
    if (!ctrl || cmd || app->focus != FOCUS_COMPOSER) return false;
    if (key == SDLK_R) {
        palette_open(app, "history: ");
        return true;
    }
    if (key == SDLK_C) {
        if (stop_active(app)) return true;
        composer_replace(app, ""); /* the abandoned line stays in history */
        return true;
    }
    return false;
}

typedef struct { gui_app_t *app; int slot; bool allowed; } trust_req_t;

static void *trust_req_main(void *arg) {
    trust_req_t *r = (trust_req_t *)arg;
    fly_approval_req_t req = { .tool = "bash", .args_json = "{\"command\":\"make test\"}", .cwd = "/tmp/repo", .prefix = "make test", .can_exact = true };
    r->allowed = gui_approve_tool_cb(&req, &r->app->approval_ctx[r->slot + 1]) == (FLY_APPROVE_PREFIX | FLY_APPROVE_SESSION);
    return nullptr;
}

static bool trust_wait_pending(gui_app_t *app, int slot) {
    for (int i = 0; i < 2000; i++) {
        pthread_mutex_lock(&app->approval_mu);
        bool hit = app->approval_busy && !app->approval_decided && app->approval_slot == slot;
        pthread_mutex_unlock(&app->approval_mu);
        if (hit) return true;
        SDL_Delay(1);
    }
    return false;
}

/* Lay out, then settle heights and scrolling before anything is shown, so nothing jumps a frame later. */
static Clay_RenderCommandArray layout_frame(gui_app_t *app, bool *unsettled) {
    bool follow = app->auto_scroll;
    Clay_RenderCommandArray cmds = build_ui(app);
    for (int pass = 0; pass < 6; pass++) {
        bool again = stream_measure(app);
        if (again && follow) app->auto_scroll = true;
        if (app->scroll_to_block_id != 0) {
            Clay_ScrollContainerData sc = Clay_GetScrollContainerData(CLAY_ID("Stream"));
            Clay_ElementData sed = Clay_GetElementData(CLAY_ID("Stream"));
            Clay_ElementData bed = Clay_GetElementData(CLAY_IDI("BlockCard", app->scroll_to_block_id));
            if (sc.found && sc.scrollPosition && sed.found && bed.found) {
                float min_y = -fmaxf(0.0f, sc.contentDimensions.height - sc.scrollContainerDimensions.height);
                float y = sc.scrollPosition->y - (bed.boundingBox.y - sed.boundingBox.y - 12.0f);
                sc.scrollPosition->y = fminf(0.0f, fmaxf(min_y, y));
                app->auto_scroll = follow = false;
            }
            if (!again) app->scroll_to_block_id = 0; /* keep aiming until heights stop changing */
            again = true;
        }
        *unsettled = update_scroll_follow(app) || again;
        if (!*unsettled) break;
        cmds = build_ui(app);
    }
    return cmds;
}

/* Times the real build_ui() on sessions of growing length. A frame must not get slower as a session grows. */
void fly_gui_frame_bench(fly_text_engine_t *te) {
    static const size_t k_turns[] = { 10, 100, 1000 };
    for (size_t t = 0; t < sizeof(k_turns) / sizeof(k_turns[0]); t++) {
        gui_app_t *app = calloc(1, sizeof(*app));
        fly_runtime_t rt = {};
        if (!app) return;
        app->rt = &rt;
        app->te = *te;
        app->win_w = 1360;
        app->win_h = 820;
        app->dpi = te->dpi_scale;
        app->zoom = 1.0f;
        app->auto_scroll = app->stream_follow = true;
        app->focus = FOCUS_COMPOSER;
        snprintf(rt.cwd, sizeof(rt.cwd), "/tmp");
        snprintf(app->launch_cwd, sizeof(app->launch_cwd), "/tmp");
        fly_blocks_init(&app->blocks);
        for (size_t i = 0; i < k_turns[t]; i++) {
            char buf[1024];
            snprintf(buf, sizeof(buf), "Why does test %zu fail?", i);
            fly_blocks_push(&app->blocks, FLY_BLK_USER, "You", buf, false);
            snprintf(buf, sizeof(buf), "line %zu one\nsrc/main.c:42: note\nಕನ್ನಡ ಸಾಲು %zu\nPASS\n", i, i);
            fly_blocks_push(&app->blocks, FLY_BLK_TOOL, "bash", buf, false);
            snprintf(buf, sizeof(buf), "## Result %zu\n\nThe parser stopped **one byte early** in `src/parse%zu.c`, so the last token was dropped.\n\n"
                     "- Fixed the bound\n- Added test %zu\n\n```c\nint n%zu = %zu;\nreturn n%zu;\n```\n", i, i, i, i, i, i);
            fly_blocks_append_markdown(&app->blocks, buf);
        }
        if (fly_clay_init(&app->clay, &app->te, 1360.0f, 820.0f, draw_custom_viz)) {
            Clay_SetCurrentContext(app->clay.clay);
            Clay_SetLayoutDimensions((Clay_Dimensions){ 1360.0f, 820.0f });
            double first = 0.0, sum = 0.0, worst = 0.0;
            int n_cmds = 0;
            for (int f = 0; f < 60; f++) {
                app->input_buf[f] = (char)('a' + f % 26); /* a key press per frame */
                app->input_len = app->input_caret = (size_t)f + 1;
                uint64_t a = SDL_GetTicksNS();
                Clay_UpdateScrollContainers(false, (Clay_Vector2){ 0, 0 }, 0.016f);
                bool unsettled = false;
                n_cmds = (int)layout_frame(app, &unsettled).length;
                draw_selection_overlay(app);
                draw_links_overlay(app);
                double ms = (double)(SDL_GetTicksNS() - a) / 1e6;
                if (f == 0) first = ms;
                else { sum += ms; if (ms > worst) worst = ms; }
            }
            printf("  ui_frame %5zu turns:      %7.2f ms/key  (first %.2f, worst %.2f ms, %d cmds)\n",
                   k_turns[t], sum / 59.0, first, worst, n_cmds);
            fly_clay_destroy(&app->clay);
        }
        *te = app->te;
        fly_blocks_destroy(&app->blocks);
        free(app->sel_lines);
        free(app->sarena.buf);
        free(app);
    }
}

/* A session far longer than Clay can lay out in full still draws, and scrolling up never moves the text being read. */
static bool selftest_window(void) {
    gui_app_t *app = calloc(1, sizeof(*app));
    fly_runtime_t rt = {};
    if (!app) return false;
    bool ok = fly_text_init(&app->te, 2.0f);
    app->rt = &rt;
    app->win_w = 1000;
    app->win_h = 700;
    app->dpi = 2.0f;
    app->zoom = 1.0f;
    app->auto_scroll = app->stream_follow = true;
    snprintf(rt.cwd, sizeof(rt.cwd), "/tmp");
    fly_blocks_init(&app->blocks);
    for (int i = 0; i < 6000; i++) {
        char buf[600];
        int n = snprintf(buf, sizeof(buf), "Reply %d.", i);
        for (int k = 0; k < i % 9; k++) n += snprintf(buf + n, sizeof(buf) - (size_t)n, " Some more words so that heights differ.\n\n");
        fly_blocks_push(&app->blocks, i % 3 ? FLY_BLK_PROSE : FLY_BLK_USER, i % 3 ? "Assistant" : "You", buf, false);
    }
    ok = ok && fly_clay_init(&app->clay, &app->te, 1000.0f, 700.0f, draw_custom_viz);
    if (ok) {
        Clay_SetCurrentContext(app->clay.clay);
        bool unsettled = false;
        ok = layout_frame(app, &unsettled).length > 20 && !unsettled;
        Clay_BoundingBox view = Clay_GetElementData(CLAY_ID("Stream")).boundingBox;
        Clay_ElementData end = Clay_GetElementData(CLAY_IDI("BlockCard", app->blocks.items[app->blocks.count - 1].id));
        ok = ok && end.found && fabsf(end.boundingBox.y + end.boundingBox.height - view.y - view.height) < 2.0f;
        for (int f = 0; ok && f < 80; f++) {
            /* Scroll up 90px: a block on screen must move exactly 90px. */
            uint32_t watch = 0;
            float before = 0.0f;
            for (size_t i = 0; i < app->blocks.count && !watch; i++) {
                if (!app->blocks.items[i].lay_drawn) continue;
                before = Clay_GetElementData(CLAY_IDI("BlockCard", app->blocks.items[i].id)).boundingBox.y;
                if (before > view.y + 20.0f) watch = app->blocks.items[i].id;
            }
            Clay_GetScrollContainerData(CLAY_ID("Stream")).scrollPosition->y += 90.0f;
            app->stream_follow = false;
            ok = layout_frame(app, &unsettled).length > 20;
            float moved = Clay_GetElementData(CLAY_IDI("BlockCard", watch)).boundingBox.y - before;
            if (fabsf(moved - 90.0f) > 1.5f) {
                printf("  window      step %d: moved %.1f px, expected 90\n", f, (double)moved);
                ok = false;
            }
        }
        /* Jumping to a block that was never laid out lands on it. */
        app->scroll_to_block_id = app->blocks.items[1234].id;
        (void)layout_frame(app, &unsettled);
        float jy = Clay_GetElementData(CLAY_IDI("BlockCard", app->blocks.items[1234].id)).boundingBox.y - view.y;
        if (fabsf(jy - 12.0f) > 1.5f) {
            printf("  window      jump landed %.1f px from the top, expected 12\n", (double)jy);
            ok = false;
        }
        /* Outline: opens at the newest prompt, draws only what is on screen, and jumps. */
        app->show_sidebar = true;
        app->sidebar_w = SIDEBAR_W;
        (void)layout_frame(app, &unsettled);
        Clay_BoundingBox ol = Clay_GetElementData(CLAY_ID("OutlineList")).boundingBox;
        Clay_ElementData lr = Clay_GetElementData(CLAY_IDI("OutlineRow", (uint32_t)(app->outline_len - 1)));
        bool ol_ok = app->outline_len == 2000 && app->outline_end - app->outline_first < 40 && lr.found &&
                     fabsf(lr.boundingBox.y + lr.boundingBox.height - ol.y - ol.height) < 2.0f;
        outline_jump(app, 700);
        (void)layout_frame(app, &unsettled);
        jy = Clay_GetElementData(CLAY_IDI("BlockCard", app->blocks.items[2100].id)).boundingBox.y - view.y;
        ol_ok = ol_ok && fabsf(jy - 12.0f) < 1.5f;
        if (!ol_ok) printf("  window      outline FAILED (rows %zu, jump %.1f)\n", app->outline_len, (double)jy);
        ok = ok && ol_ok;
        /* Control tab: Global + This Project sections lay out, and the cache rebuild runs. */
        app->sidebar_tab = 1;
        app->control_open = CTRL_AGENTS | CTRL_SKILLS | CTRL_INHERITED;
        app->control_key_cwd[0] = '\0';
        (void)layout_frame(app, &unsettled);
        bool ctl_ok = Clay_GetElementData(CLAY_ID("SidebarWorkspace")).found &&
                      Clay_GetElementData(CLAY_ID("ControlList")).found &&
                      Clay_GetElementData(CLAY_IDI("ControlRow", 0)).found &&
                      Clay_GetElementData(CLAY_IDI("ControlRow", 6)).found &&
                      Clay_GetElementData(CLAY_IDI("ControlRow", 7)).found &&
                      Clay_GetElementData(CLAY_IDI("ControlRow", 8)).found &&
                      Clay_GetElementData(CLAY_ID("SidebarTabControl")).found &&
                      strcmp(app->control_key_cwd, rt.cwd) == 0;
        if (!ctl_ok) printf("  window      control tab FAILED\n");
        ok = ok && ctl_ok;
        /* Sessions tab: Workspaces section + windowed old-session list lay out cleanly. */
        fly_workspace_record_t dummy_ws = {};
        snprintf(dummy_ws.id, sizeof(dummy_ws.id), "ws-1");
        snprintf(dummy_ws.name, sizeof(dummy_ws.name), "alpha");
        snprintf(dummy_ws.root_path, sizeof(dummy_ws.root_path), "/tmp/alpha");
        fly_workspace_record_t *saved_ws = app->workspaces;
        size_t saved_wc = app->workspace_count;
        app->workspaces = &dummy_ws;
        app->workspace_count = 1;
        fly_session_record_t dummy_sess[2] = {};
        snprintf(dummy_sess[0].id, sizeof(dummy_sess[0].id), "s-old");
        snprintf(dummy_sess[0].name, sizeof(dummy_sess[0].name), "Older work");
        snprintf(dummy_sess[0].cwd, sizeof(dummy_sess[0].cwd), "/tmp");
        dummy_sess[0].created_at_ms = 100;
        dummy_sess[0].updated_at_ms = 999; /* recently touched, must still stay below newer-created */
        snprintf(dummy_sess[1].id, sizeof(dummy_sess[1].id), "s-new");
        snprintf(dummy_sess[1].name, sizeof(dummy_sess[1].name), "Newer work");
        snprintf(dummy_sess[1].cwd, sizeof(dummy_sess[1].cwd), "/tmp");
        dummy_sess[1].created_at_ms = 200;
        dummy_sess[1].updated_at_ms = 200;
        fly_session_record_t *saved_sess = app->sessions;
        size_t saved_sc = app->session_count;
        app->sessions = dummy_sess;
        app->session_count = 2;
        size_t sorder[4] = {};
        bool sort_ok = sessions_sorted_order(app, sorder, 4) == 2 && sorder[0] == 1 && sorder[1] == 0;
        app->sidebar_tab = 2;
        (void)layout_frame(app, &unsettled);
        bool sess_ok = sort_ok &&
                       Clay_GetElementData(CLAY_ID("SidebarTabSessions")).found &&
                       Clay_GetElementData(CLAY_ID("WsList")).found &&
                       Clay_GetElementData(CLAY_IDI("WsRow", 0)).found &&
                       Clay_GetElementData(CLAY_ID("SessionsList")).found &&
                       Clay_GetElementData(CLAY_IDI("SessionRow", 0)).found &&
                       Clay_GetElementData(CLAY_IDI("SessionRow", 1)).found;
        if (!sess_ok) printf("  window      sessions tab FAILED\n");
        ok = ok && sess_ok;
        fly_remote_server_t grems[2] = {};
        snprintf(grems[0].name, sizeof(grems[0].name), "box-a");
        snprintf(grems[0].host, sizeof(grems[0].host), "u@alpha.test");
        snprintf(grems[1].name, sizeof(grems[1].name), "box-b");
        snprintf(grems[1].host, sizeof(grems[1].host), "beta.test");
        fly_remote_server_t *saved_rems = rt.remotes;
        size_t saved_rc = rt.remote_count;
        rt.remotes = grems;
        rt.remote_count = 2;
        sess_side_item_t gitems[16];
        size_t gn = sessions_sidebar_items(app, gitems, 16);
        (void)layout_frame(app, &unsettled);
        bool grp_ok = strcmp(remote_host_label(&grems[0]), "alpha.test") == 0 &&
                      strcmp(remote_host_label(&grems[1]), "beta.test") == 0 &&
                      gn == 5 && gitems[0].kind == SESS_IT_HDR && gitems[0].host == 255 &&
                      gitems[1].kind == SESS_IT_LOCAL && gitems[2].kind == SESS_IT_LOCAL &&
                      gitems[3].kind == SESS_IT_HDR && gitems[3].host == 0 &&
                      gitems[4].kind == SESS_IT_HDR && gitems[4].host == 1 &&
                      Clay_GetElementData(CLAY_IDI("SessHostHdr", 0)).found &&
                      Clay_GetElementData(CLAY_IDI("SessHostHdr", 1)).found &&
                      Clay_GetElementData(CLAY_IDI("SessHostHdr", 2)).found;
        if (!grp_ok) printf("  window      remote sessions grouped by hostname FAILED\n");
        ok = ok && grp_ok;
        rt.remotes = saved_rems;
        rt.remote_count = saved_rc;
        app->workspaces = saved_ws;
        app->workspace_count = saved_wc;
        app->sessions = saved_sess;
        app->session_count = saved_sc;
        app->sidebar_tab = 0;
        app->show_sidebar = false;
        /* Split view: panes fill the space, and dragging each divider moves it to the mouse. */
        app->grid_2x2 = true;
        app->split_x = app->split_y = 0.5f;
        app->hover_split_idx = -1;
        for (int i = 2; i < 4; i++) {
            Clay_BoundingBox d = { 0 };
            (void)layout_frame(app, &unsettled);
            bool hit = split_line(app, i, &d) && split_at(app, d.x + (i == 3 ? 20.0f : 0.0f), d.y + (i == 3 ? 0.0f : 20.0f)) == i;
            app->drag_split_idx = i;
            split_drag(app, 300.0f, 200.0f);
            (void)layout_frame(app, &unsettled);
            hit = hit && split_line(app, i, &d) && fabsf(i == 2 ? d.x - 300.0f : d.y - 200.0f) < 4.0f;
            split_drag(app, -50.0f, -50.0f);
            hit = hit && fabsf((i == 2 ? app->split_x : app->split_y) - 0.2f) < 0.001f;
            if (!hit) printf("  window      split divider %d FAILED\n", i);
            ok = ok && hit;
        }
        Clay_BoundingBox last = Clay_GetElementData(CLAY_IDI("GridPane", 3)).boundingBox;
        Clay_BoundingBox comp = Clay_GetElementData(CLAY_ID("ComposerRow")).boundingBox;
        ok = ok && fabsf(last.x + last.width - 994.0f) < 1.5f && last.y + last.height <= comp.y && comp.y + comp.height <= 676.0f;
        /* Wrapped lines stack; Clay lays children out sideways unless the container says otherwise. */
        app->grid_2x2 = false;
        app->auto_scroll = app->stream_follow = true;
        char lng[1400] = "- ";
        for (int i = 0; i < 90; i++) strcat(lng, "plain words ");
        uint32_t li = fly_blocks_push(&app->blocks, FLY_BLK_PROSE, "Assistant", lng, false)->id;
        lng[0] = '+';
        uint32_t di = fly_blocks_push(&app->blocks, FLY_BLK_DIFF, "a.c", lng, false)->id;
        (void)layout_frame(app, &unsettled);
        size_t stacked = 0;
        Clay_BoundingBox prev = { 0 };
        for (size_t i = 0; i < app->sel_line_count; i++) {
            if (app->sel_lines[i].block_id != li) continue;
            Clay_BoundingBox b = Clay_GetElementData(CLAY_IDI("SelLn", (uint32_t)i)).boundingBox;
            if (stacked > 0 && (fabsf(b.x - prev.x) > 0.5f || b.y <= prev.y)) { stacked = 0; break; }
            prev = b;
            stacked++;
        }
        float dh = Clay_GetElementData(CLAY_IDI("BlockCard", di)).boundingBox.height;
        if (stacked < 3 || dh < 90.0f) {
            printf("  window      wrapped lines FAILED (list lines %zu, diff height %.0f)\n", stacked, (double)dh);
            ok = false;
        }
        /* Three tools with thinking between them are one row; opening shows all, a jump inside opens it, a running tool stays out. */
        size_t g = app->blocks.count;
        for (int i = 0; i < 5; i++) {
            fly_ui_block_t *t = fly_blocks_push(&app->blocks, i == 1 ? FLY_BLK_THINKING : FLY_BLK_TOOL, "bash", "out", true);
            t->dur_ms = 40000;
            t->is_error = i == 2;
            t->is_running = i == 4;
        }
        fly_ui_block_t *gb = &app->blocks.items[g];
        (void)layout_frame(app, &unsettled);
        bool gok = gb[0].group_n == 3 && !gb[0].folded && gb[1].folded && gb[3].folded && !gb[4].folded && gb[0].lay_h < 45.0f &&
                   Clay_GetElementData(CLAY_IDI("GroupHdr", gb[0].id)).found && !gb[3].lay_drawn && gb[4].lay_drawn;
        tool_group_toggle(app, g);
        (void)layout_frame(app, &unsettled);
        gok = gok && !gb[1].folded && gb[3].lay_drawn;
        gb[2].collapsed = false;
        tool_group_toggle(app, g);
        (void)layout_frame(app, &unsettled);
        gok = gok && gb[2].folded && gb[2].collapsed;
        app->scroll_to_block_id = gb[3].id;
        (void)layout_frame(app, &unsettled);
        gok = gok && gb[0].group_open && !gb[3].folded;
        if (!gok) printf("  window      tool groups FAILED\n");
        ok = ok && gok;
        fly_clay_destroy(&app->clay);
    }
    char esc[] = "a\\nb\\\\n";
    history_unescape(esc);
    ok = ok && strcmp(esc, "a\nb\\n") == 0;
    fly_blocks_destroy(&app->blocks);
    fly_text_destroy(&app->te);
    free(app->sel_lines);
    free(app->sarena.buf);
    free(app->outline);
    free(app);
    return ok;
}

/* Files count once per prompt, only if really changed; errors are listed after them in order. */
static bool selftest_outline(gui_app_t *app) {
    fly_blocks_init(&app->blocks);
    fly_block_stream_t *bs = &app->blocks;
    snprintf(app->rt->cwd, sizeof(app->rt->cwd), "/r");
    fly_blocks_push(bs, FLY_BLK_USER, "You", "\n Fix it\nplease", false);
    for (int i = 0; i < 2; i++) fly_block_tool_end(fly_blocks_tool_start(bs, "edit", "e", "{\"path\":\"/r/src/a.c\",\"oldText\":\"x\",\"newText\":\"y\"}"), "done", false);
    fly_block_tool_end(fly_blocks_tool_start(bs, "write", "w", "{\"path\":\"b.c\",\"content\":\"x\"}"), "done", false);
    fly_block_tool_end(fly_blocks_tool_start(bs, "write", "w", "{\"path\":\"no.c\",\"content\":\"x\"}"), "denied", true);
    fly_block_tool_end(fly_blocks_tool_start(bs, "read", "r", "{\"path\":\"c.c\"}"), "x", false);
    fly_blocks_append_markdown(bs, "```diff\n--- a/p.c\n+++ b/p.c\n@@ -1 +1 @@\n-x\n+y\n```\n"); /* only proposed */
    fly_blocks_push(bs, FLY_BLK_USER, "You", "again", false);
    fly_block_tool_end(fly_blocks_tool_start(bs, "edit", "e", "{\"path\":\"/r/src/a.c\",\"oldText\":\"y\",\"newText\":\"z\"}"), "done", false);
    fly_blocks_push(bs, FLY_BLK_ERROR, "Error", "timed out", false);
    static const char *const want[] = { "Fix it", "src/a.c", "b.c", "Failed: write no.c", "again", "src/a.c", "Error: timed out" };
    outline_build(app);
    bool ok = app->outline_len == sizeof(want) / sizeof(want[0]);
    for (size_t i = 0; i < app->outline_len; i++) {
        char l[640];
        outline_label(app, &bs->items[app->outline[i].block], app->outline[i].kind, l, sizeof(l));
        if (ok && strcmp(l, want[i]) == 0) continue;
        printf("  flow        outline row %zu: '%s'\n", i, l);
        ok = false;
    }
    fly_blocks_destroy(bs);
    fly_blocks_init(bs);
    free(app->outline);
    app->outline = nullptr;
    app->outline_len = app->outline_cap = 0;
    app->rt->cwd[0] = '\0';
    return ok;
}

static bool selftest_xray(void) {
    fly_trace_clear();
    fly_trace_set_capture_wire(true);
    (void)fly_trace_turn_begin("xs1", "claude-sonnet-4-6", "hi");
    fly_trace_span_simple(FLY_TRACE_CAT_DECISION, FLY_TRACE_OK, "context", "ws=alpha trust=allow");
    static const char body[] = "{\"test\":true}";
    fly_trace_span_t ws = { .cat = FLY_TRACE_CAT_WIRE, .status = FLY_TRACE_OK, .bytes_out = sizeof(body) - 1u };
    snprintf(ws.title, sizeof(ws.title), "anthropic");
    snprintf(ws.detail, sizeof(ws.detail), "POST /v1/messages · HTTP 200");
    fly_trace_span_add(&ws, body, sizeof(body) - 1u);
    fly_trace_span_t ps = { .cat = FLY_TRACE_CAT_PERF, .status = FLY_TRACE_OK, .in_tok = 100, .out_tok = 20 };
    snprintf(ps.title, sizeof(ps.title), "llm");
    fly_trace_span_add(&ps, nullptr, 0);
    fly_trace_turn_end();

    fly_runtime_t rt = {};
    fly_runtime_opts_t po = { .mode = FLY_MODE_PRINT, .db_path = ":memory:", .cwd = "/tmp", .no_tools = true, .provider = "anthropic", .model_id = "claude-sonnet-4-6" };
    if (fly_runtime_init(&rt, &po) != FLY_OK) { fly_trace_set_capture_wire(false); fly_trace_clear(); return false; }

    fly_clay_ctx_t clay;
    gui_app_t *app = calloc(1, sizeof(*app));
    bool ok = false;
    if (app && fly_text_init(&app->te, 1.0f) && fly_clay_init(&clay, &app->te, 1280.0f, 800.0f, nullptr)) {
        app->rt = &rt;
        app->th = gui_theme_for(false, false);
        app->win_w = 1280;
        app->win_h = 800;
        app->drawer_w = 500.0f;
        app->show_drawer = true;
        app->drawer_mode = 7;
        app->xray_sections = 0x07u;
        app->xray_open_span = 1;
        Clay_BeginLayout();
        gui_draw_drawer_panel(app, &app->th, 740.0f);
        (void)Clay_EndLayout();
        ok = Clay_GetElementData(CLAY_ID("XrayModeBtn")).found &&
             Clay_GetElementData(CLAY_IDI("XraySec", 0)).found &&
             Clay_GetElementData(CLAY_IDI("XraySec", 1)).found &&
             Clay_GetElementData(CLAY_IDI("XraySec", 2)).found;
        fly_clay_destroy(&clay);
        fly_text_destroy(&app->te);
    }
    if (app) {
        str_arena_free(&app->sarena);
        free(app);
    }
    fly_runtime_destroy(&rt);
    fly_trace_set_capture_wire(false);
    fly_trace_clear();
    return ok;
}

static bool selftest_workspaces(void) {
    fly_runtime_t rt = {};
    fly_runtime_opts_t po = { .mode = FLY_MODE_PRINT, .db_path = ":memory:", .cwd = "/tmp", .no_tools = true, .provider = "openai-completions", .model_id = "base" };
    if (fly_runtime_init(&rt, &po) != FLY_OK) return false;
    bool ok = true;

    fly_workspace_record_t ws = {};
    ok = ok && fly_store_workspace_create(rt.store, "alpha", "/tmp/ws-test-proj", &ws) == FLY_OK;
    snprintf(ws.model_provider, sizeof(ws.model_provider), "anthropic");
    snprintf(ws.model_id, sizeof(ws.model_id), "claude-sonnet-4-6");
    snprintf(ws.thinking_level, sizeof(ws.thinking_level), "medium");
    snprintf(ws.tool_mode, sizeof(ws.tool_mode), "ask");
    ok = ok && fly_store_workspace_update(rt.store, &ws) == FLY_OK;
    rt.workspace = ws;

    /* Trust key uses canonical workspace root_path; memory scope uses ws:<id>. */
    char mscope[96];
    ok = ok && strcmp(fly_runtime_trust_key(&rt), "/tmp/ws-test-proj") == 0;
    ok = ok && strncmp(fly_runtime_memory_scope(&rt, mscope, sizeof(mscope)), "ws:", 3) == 0 &&
         strcmp(mscope + 3, ws.id) == 0;

    /* New session inherits workspace_id and defaults. */
    ok = ok && fly_runtime_new_session(&rt, "ws-s-init", nullptr) == FLY_OK;
    ok = ok && strcmp(rt.session.workspace_id, ws.id) == 0 &&
         strcmp(rt.provider_buf, "anthropic") == 0 &&
         strcmp(rt.model_buf, "claude-sonnet-4-6") == 0 &&
         rt.tool_mode == 1 &&
         strcmp(rt.session.thinking_level, "medium") == 0;

    /* Palette ws: filter and session meta display [alpha]. */
    gui_app_t *app = calloc(1, sizeof(*app));
    if (!app) { fly_runtime_destroy(&rt); return false; }
    app->rt = &rt;
    refresh_sessions(app);
    snprintf(app->palette_buf, sizeof(app->palette_buf), "ws: alp");
    palette_item_t *items = calloc(FLY_PALETTE_MAX, sizeof(*items));
    char expect_cmd[96];
    snprintf(expect_cmd, sizeof(expect_cmd), "@ws:%s", ws.id);
    ok = ok && items && collect_palette_items(app, items, FLY_PALETTE_MAX) == 1 &&
         strcmp(items[0].cmd, expect_cmd) == 0 && strcmp(items[0].hint, "active") == 0 &&
         strstr(items[0].sub, "ws-test-proj") != nullptr;
    char meta[128] = "";
    format_session_meta_ws(app, &rt.session, meta, sizeof(meta));
    ok = ok && strstr(meta, "[alpha]") != nullptr && strstr(meta, "/tmp") != nullptr;

    /* Deleting workspace detaches session back to Independent (ON DELETE SET NULL). */
    ok = ok && fly_store_workspace_delete(rt.store, ws.id) == FLY_OK;
    fly_session_record_t after = {};
    ok = ok && fly_store_session_get(rt.store, "ws-s-init", &after) == FLY_OK && after.workspace_id[0] == '\0';

    free(items);
    free(app->sessions);
    free(app->workspaces);
    free(app);
    fly_runtime_destroy(&rt);
    return ok;
}

static bool selftest_flow(void) {
    bool ok = fly_blocks_tool_self_test();

    ok = ok && palette_score("Review changes", "chg") > 0 && palette_score("Review changes", "xyz") < 0 &&
         palette_score("Theme: system", "theme") > palette_score("Syntax highlight themes", "theme") &&
         palette_score("Review changes", "change") > palette_score("Exchange rates", "change");

    gui_app_t *app = calloc(1, sizeof(*app));
    fly_runtime_t rt = {};
    if (!app) return false;
    app->rt = &rt;
    fly_session_record_t sess[2] = {};
    snprintf(sess[0].id, sizeof(sess[0].id), "s-one");
    snprintf(sess[0].name, sizeof(sess[0].name), "Fix login bug");
    snprintf(sess[1].id, sizeof(sess[1].id), "s-two");
    snprintf(sess[1].name, sizeof(sess[1].name), "Release notes");
    app->sessions = sess;
    app->session_count = 2;
    palette_item_t *it = calloc(FLY_PALETTE_MAX, sizeof(*it));
    if (!it) { free(app); return false; }
    int n = collect_palette_items(app, it, FLY_PALETTE_MAX);
    ok = ok && n > FLY_PALETTE_ROWS && strncmp(it[n - 1].label, "Demo:", 5) == 0;
    app->is_streaming = true;
    ok = ok && collect_palette_items(app, it, FLY_PALETTE_MAX) == n + 1 && strcmp(it[0].cmd, "/stop") == 0;
    app->is_streaming = false;
    snprintf(app->palette_recent[0], sizeof(app->palette_recent[0]), "/logs");
    (void)collect_palette_items(app, it, FLY_PALETTE_MAX);
    ok = ok && strcmp(it[0].cmd, "/logs") == 0;
    snprintf(app->palette_buf, sizeof(app->palette_buf), "login");
    n = collect_palette_items(app, it, FLY_PALETTE_MAX);
    ok = ok && n > 0 && strcmp(it[0].cmd, "@sess:s-one") == 0;
    snprintf(app->palette_buf, sizeof(app->palette_buf), "session: ");
    ok = ok && collect_palette_items(app, it, FLY_PALETTE_MAX) == 2;
    app->palette_buf[0] = '\0';
    palette_move(app, -1);
    ok = ok && app->palette_sel >= FLY_PALETTE_ROWS && app->palette_sel < app->palette_top + FLY_PALETTE_ROWS;
    free(it);

    copy_flash_start(app, COPY_FLASH_BLOCK, 42, 0, 0);
    uint64_t fnow = app->copy_flash_until_ms - app->copy_flash_dur_ms;
    ok = ok && copy_flash_strength(app, fnow) > 0.99f &&
         copy_flash_strength(app, fnow + app->copy_flash_dur_ms / 2u) > 0.1f &&
         copy_flash_strength(app, fnow + app->copy_flash_dur_ms / 2u) < 0.5f &&
         copy_flash_strength(app, app->copy_flash_until_ms) == 0.0f;
    app->copy_flash_kind = COPY_FLASH_NONE;

    /* A draft survives browsing history, editing an older prompt, and an oversized paste. */
    snprintf(rt.cwd, sizeof(rt.cwd), "/here");
    history_push(&app->history, "make test", "/here", 1);
    history_push(&app->history, "ls", "/there", 1);
    history_push(&app->history, "git log", "/there", 1);
    history_push(&app->history, "ls", "/there", 1);
    palette_item_t hits[4];
    snprintf(app->palette_buf, sizeof(app->palette_buf), "history: ");
    ok = ok && collect_palette_items(app, hits, 4) == 3 && strcmp(hits[0].label, "make test") == 0 &&
         strcmp(hits[1].label, "ls") == 0 && app->history.items[2].uses == 2;
    app->history.items[1].ok = 0; /* git log */
    app->history.items[0].ts_ms = 1; /* make test */
    static const struct { const char *q; int n; const char *first; } k_find[] = {
        { "history: failed:", 1, "git log" }, { "history: today: in:ther", 2, "ls" }, { "history: today: make", 0, "" },
        { "history: maek test", 1, "make test" }, { "history: mxyk", 0, "" },
    };
    for (size_t i = 0; i < sizeof(k_find) / sizeof(k_find[0]); i++) {
        snprintf(app->palette_buf, sizeof(app->palette_buf), "%s", k_find[i].q);
        int hn = collect_palette_items(app, hits, 4);
        ok = ok && hn == k_find[i].n && (hn == 0 || strcmp(hits[0].label, k_find[i].first) == 0);
    }
    app->palette_buf[0] = '\0';

    /* Used things leave the empty screen and the next ones take their place. */
    int show[FLY_DISCOVER_SHOWN];
    history_push(&app->history, "/history import", "/here", 1);
    history_push(&app->history, "!imported", "", 1);
    ok = ok && discover_items(app, show) == 2 && show[0] == 1 && show[1] == 2;
    history_push(&app->history, "!ls", "/here", 1);
    ok = ok && discover_items(app, show) == 1 && show[0] == 2;

    /* The suggestion shows only at the end of a `!` line and only a key takes it. */
    if (fly_store_open(":memory:", &rt.store) != FLY_OK) ok = false;
    ok = ok && fly_store_history_add(rt.store, 1, "s", "/here", "shell", "!git status --short", nullptr) == FLY_OK;
    app->focus = FOCUS_COMPOSER;
    composer_replace(app, "git s");
    ghost_update(app);
    ok = ok && !app->ghost[0] && !ghost_key(app, SDLK_TAB, SDL_KMOD_NONE);
    composer_replace(app, "!git s");
    ghost_update(app);
    ok = ok && strcmp(app->ghost, "tatus --short") == 0 && strcmp(app->input_buf, "!git s") == 0 && ghost_key(app, SDLK_RIGHT, SDL_KMOD_LALT) &&
         strcmp(app->input_buf, "!git status") == 0;
    ghost_update(app);
    ok = ok && ghost_key(app, SDLK_RIGHT, SDL_KMOD_NONE) && strcmp(app->input_buf, "!git status --short") == 0;
    ghost_update(app);
    ok = ok && !app->ghost[0];
    fly_store_close(rt.store);
    rt.store = nullptr;
    composer_replace(app, "");

    history_push(&app->history, "old prompt", "/here", 1);
    composer_replace(app, "my draft");
    history_step(app, -1);
    ok = ok && strcmp(app->input_buf, "old prompt") == 0;
    history_step(app, 1);
    ok = ok && strcmp(app->input_buf, "my draft") == 0;
    composer_replace(app, "older text");
    history_step(app, -1);
    ok = ok && strcmp(app->input_buf, "my draft") == 0;
    char *big = malloc(FLY_COMPOSER_MAX + 1);
    if (big) {
        memset(big, 'x', FLY_COMPOSER_MAX);
        big[FLY_COMPOSER_MAX] = '\0';
        edit_field_t f = active_edit_field(app);
        app->input_sel_active = true;
        app->input_sel_focus = FOCUS_COMPOSER;
        app->input_sel_anchor = 0;
        ok = ok && !insert_checked(app, &f, big) && strcmp(app->input_buf, "my draft") == 0;
        free(big);
    }

    /* Templates: {name} parts are selected in turn; other braces are left alone. */
    template_insert(app, "t", "Fix {file} so {ಹೆಸರು} works, not { x } or {\"a\":1}");
    ok = ok && app->input_sel_active && app->input_sel_anchor == 4 && app->input_caret == 10;
    ok = ok && placeholder_next(app) && app->input_sel_anchor == 14 && placeholder_next(app) && app->input_sel_anchor == 4;
    template_insert(app, "t", "plain");
    ok = ok && !app->input_sel_active && app->input_caret == 5 && !placeholder_next(app);

    /* Typed paths: ~ is home, relative ones start in the workspace. */
    const char *home = getenv("HOME");
    char tp[1088], want[1088];
    typed_path(app, "~/a b.html", tp, sizeof(tp));
    snprintf(want, sizeof(want), "%s/a b.html", home ? home : "");
    ok = ok && (!home || !home[0] || strcmp(tp, want) == 0);
    typed_path(app, "x.html", tp, sizeof(tp));
    ok = ok && strcmp(tp, "/here/x.html") == 0;
    typed_path(app, "/t/x.html", tp, sizeof(tp));
    ok = ok && strcmp(tp, "/t/x.html") == 0;

    /* Following stops when the reader scrolls up and resumes at the bottom. */
    Clay_Vector2 pos = { 0, -500 };
    Clay_ScrollContainerData sc = { .scrollPosition = &pos, .scrollContainerDimensions = { 100, 400 }, .contentDimensions = { 100, 1000 }, .found = true };
    ok = ok && !scrolled_to_bottom(sc) && scroll_to_bottom(sc) && pos.y == -600.0f && scrolled_to_bottom(sc) && !scroll_to_bottom(sc);

    /* Ctrl+L / /clear keeps blocks in scrollback and shrinks the spacer as new blocks arrive. */
    fly_ui_block_t *cb = fly_blocks_push(&app->blocks, FLY_BLK_PROSE, "a", "earlier", false);
    if (cb) cb->lay_h = 80.0f;
    clear_stream_view(app);
    ok = ok && app->blocks.count == 1 && stream_clear_pad(app, 400.0f) == 400.0f;
    cb = fly_blocks_push(&app->blocks, FLY_BLK_PROSE, "b", "newer", false);
    if (cb) cb->lay_h = 150.0f;
    ok = ok && stream_clear_pad(app, 400.0f) < 400.0f && stream_clear_pad(app, 100.0f) == 0.0f;
    clear_blocks_with_textures(app);
    ok = ok && app->stream_clear_at == 0;

    /* A secret is not sent or queued until confirmed, and the dialog does not show it. */
    if (fly_store_open(":memory:", &rt.store) != FLY_OK) ok = false;
    app->is_streaming = true;
    composer_replace(app, "log in, the password is hunter2");
    composer_send(app, true, false);
    ok = ok && app->show_confirm && app->prompt_queue_len == 0 && strstr(app->input_buf, "hunter2") &&
         strstr(app->confirm_body, "[redacted]") && !strstr(app->confirm_body, "hunter2");
    confirm_run(app);
    ok = ok && !app->show_confirm && app->prompt_queue_len == 1 && strstr(app->prompt_queue[0], "hunter2") && app->input_len == 0;
    composer_replace(app, "why is the password field empty?");
    composer_send(app, true, false);
    ok = ok && !app->show_confirm && app->prompt_queue_len == 2;
    while (app->prompt_queue_len > 0) free(prompt_queue_pop(app));

    ok = selftest_outline(app) && ok;

    /* "session: words" also finds sessions by what was said in them. */
    fly_session_record_t fs = {};
    fly_entry_record_t fe = { .kind = FLY_ENTRY_MESSAGE, .role = FLY_ROLE_USER, .ts_ms = 1, .text_body = strdup("tune the zebra cache") };
    snprintf(fe.session_id, sizeof(fe.session_id), "s-text");
    ok = ok && fly_store_session_create(rt.store, "/r", "s-text", nullptr, &fs) == FLY_OK && fly_store_entry_append(rt.store, &fe) == FLY_OK;
    fly_entry_record_free(&fe);
    app->sessions = nullptr;
    app->session_count = 0;
    refresh_sessions(app);
    snprintf(app->palette_buf, sizeof(app->palette_buf), "session: zeb");
    run_fts_search(app);
    palette_item_t *found = calloc(FLY_PALETTE_MAX, sizeof(*found));
    ok = ok && found && collect_palette_items(app, found, FLY_PALETTE_MAX) == 1 && strcmp(found[0].cmd, "@sess:s-text") == 0 &&
         isdigit((unsigned char)found[0].sub[0]) && strstr(found[0].sub, " · /r") != nullptr;
    free(found);
    free(app->fts_hits);
    free(app->sessions);
    free(app->workspaces);
    fly_store_close(rt.store);

    history_free(&app->history);
    free(app->draft_stash);
    free(app);
    return ok;
}

static double lum(Clay_Color c) {
    double v[3] = { c.r / 255.0, c.g / 255.0, c.b / 255.0 };
    for (int i = 0; i < 3; i++) v[i] = v[i] <= 0.04045 ? v[i] / 12.92 : pow((v[i] + 0.055) / 1.055, 2.4);
    return 0.2126 * v[0] + 0.7152 * v[1] + 0.0722 * v[2];
}

static bool readable(Clay_Color text, Clay_Color bg) {
    double a = lum(text), b = lum(bg);
    return (fmax(a, b) + 0.05) / (fmin(a, b) + 0.05) >= 4.5;
}

static bool selftest_theme(void) {
    bool ok = true;
    for (int i = 0; i < 4; i++) {
        gui_theme_t t = gui_theme_for((i & 1) != 0, (i & 2) != 0);
        const Clay_Color text[] = { t.text_hi, t.text_dim, t.accent, t.green, t.amber, t.red };
        const Clay_Color on[] = { t.bg, t.sidebar_bg, t.card, t.card_hi, t.accent_bg, t.err_bg };
        for (size_t a = 0; a < 6; a++) for (size_t b = 0; b < 6; b++) ok = readable(text[a], on[b]) && ok;
        ok = readable(t.green, t.add_bg) && readable(t.red, t.del_bg) && readable(t.accent, t.hunk_bg) && t.border.a > 0 && ok;
    }
    static fly_runtime_t rt; /* too big for the stack */
    gui_app_t *app = calloc(1, sizeof(*app));
    if (!app) return false;
    app->rt = &rt;
    snprintf(rt.cwd, sizeof(rt.cwd), "/tmp/x");
    snprintf(rt.model_buf, sizeof(rt.model_buf), "m");
    snprintf(app->model_tested, sizeof(app->model_tested), "m|");
    ok = setup_visible(app) && folder_chosen(app) && !model_verified(app) && ok;
    app->model_test_ok = true;
    ok = model_verified(app) && ok;
    snprintf(rt.model_buf, sizeof(rt.model_buf), "other");
    ok = !model_verified(app) && ok;
    tour_mark(app, FLY_TOUR_ASK);
    ok = !setup_visible(app) && app->tour_active_idx == FLY_TOUR_APPROVE && ok;
    snprintf(rt.cwd, sizeof(rt.cwd), "/");
    ok = setup_visible(app) && !folder_chosen(app) && ok;
    free(app);
    gui_theme_t t = gui_theme_for(false, false);
    return ok && status_color(&t, "Commit failed: x").r == t.red.r && status_color(&t, "Tool mode: ask (not saved)").r == t.red.r &&
           status_color(&t, "Waiting for approval: bash").r == t.amber.r && status_color(&t, "Committed changes").r == t.green.r &&
           status_color(&t, "Pane 2 active").r == t.text_dim.r;
}

typedef struct { int answer, asked; char prefix[64], why[64]; bool can_exact, can_tool, sandbox, told_sandbox, unconfined; } allow_probe_t;

static int allow_probe_ask(const fly_approval_req_t *req, void *ctx) {
    allow_probe_t *p = (allow_probe_t *)ctx;
    p->asked++;
    p->can_exact = req->can_exact;
    p->unconfined = req->unconfined;
    p->can_tool = req->can_tool;
    snprintf(p->prefix, sizeof(p->prefix), "%s", req->prefix);
    return p->answer;
}

static void allow_probe_why(const char *tool_call_id, const char *why, void *ctx) {
    (void)tool_call_id;
    allow_probe_t *p = (allow_probe_t *)ctx;
    p->told_sandbox = strncmp(why, "in sandbox: ", 12) == 0;
    snprintf(p->why, sizeof(p->why), "%s", why + (p->told_sandbox ? 12 : 0));
}

/* Runs one tool call through the real gate. Returns 'r' = ran unasked, 'y' = asked and ran, 'n' = asked and blocked, 'b' = blocked unasked. */
static char allow_probe_run(fly_runtime_t *rt, allow_probe_t *p, const char *tool, const char *key, const char *val, int answer) {
    fly_arena_t ar;
    fly_arena_init(&ar, 0);
    fly_buf_t b;
    fly_buf_init(&b);
    (void)fly_buf_append_fmt(&b, "{\"%s\":\"%s\"}", key, val);
    fly_json_t *args = nullptr;
    (void)fly_json_parse(&ar, b.data, b.len, &args, nullptr, 0);
    fly_tool_call_t tc = { .id = (char *)"c1", .name = (char *)tool, .args_json = b.data };
    fly_before_tool_result_t out = {};
    p->answer = answer;
    p->asked = 0;
    p->sandbox = false;
    p->why[0] = p->prefix[0] = '\0';
    (void)rt->agent.config.hooks.before_tool_call(&tc, args, &out, rt);
    p->sandbox = out.sandbox;
    free(out.reason);
    fly_buf_free(&b);
    fly_arena_destroy(&ar);
    return p->asked ? (out.block ? 'n' : 'y') : (out.block ? 'b' : 'r');
}

static bool selftest_allow(void) {
    fly_runtime_t rt = {};
    fly_runtime_opts_t po = { .mode = FLY_MODE_PRINT, .db_path = ":memory:", .cwd = "/tmp", .no_tools = true, .provider = "anthropic", .model_id = "m" };
    if (fly_runtime_init(&rt, &po) != FLY_OK) return false;
    allow_probe_t p = {};
    rt.tool_mode = 1;
    rt.approve_tool_fn = allow_probe_ask;
    rt.tool_allowed_fn = allow_probe_why;
    rt.approve_tool_ctx = &p;
    fly_toml_destroy(&rt.config);
    static const char cfg[] = "tool_allow = \"bash:git push,write:docs/\"\n";
    char err[128];
    bool ok = rt.store && fly_toml_parse(&rt.config, cfg, strlen(cfg), err, sizeof(err)) == FLY_OK;
    ok = ok && allow_probe_run(&rt, &p, "bash", "command", "ls -la", 0) == 'r' && strcmp(p.why, "read-only") == 0;
    ok = ok && allow_probe_run(&rt, &p, "read", "path", "a.c", 0) == 'r' && !p.why[0];
    ok = ok && allow_probe_run(&rt, &p, "bash", "command", "make test", FLY_APPROVE_ONCE) == 'y' && strcmp(p.prefix, "make test") == 0 && p.can_exact && !p.can_tool;
    ok = ok && allow_probe_run(&rt, &p, "bash", "command", "make test", FLY_APPROVE_PREFIX) == 'y';
    ok = ok && allow_probe_run(&rt, &p, "bash", "command", "make test V=1", 0) == 'r' && strcmp(p.why, "make test") == 0;
#ifdef __APPLE__
    ok = ok && p.sandbox && p.told_sandbox && allow_probe_run(&rt, &p, "bash", "command", "make install", FLY_APPROVE_ONCE) == 'y' && !p.sandbox;
#endif
    ok = ok && allow_probe_run(&rt, &p, "bash", "command", "make test; rm -rf x", 0) == 'n';
    ok = ok && allow_probe_run(&rt, &p, "bash", "command", "rm x", FLY_APPROVE_EXACT | FLY_APPROVE_SESSION) == 'y' && !p.prefix[0];
    ok = ok && allow_probe_run(&rt, &p, "bash", "command", "rm x", 0) == 'r' && allow_probe_run(&rt, &p, "bash", "command", "rm xy", 0) == 'n';
    /* A subagent has its own session but uses the rules of the one that started it. */
    char own[64];
    snprintf(own, sizeof(own), "%s", rt.session.id);
    snprintf(rt.session.id, sizeof(rt.session.id), "other");
    ok = ok && allow_probe_run(&rt, &p, "bash", "command", "rm x", 0) == 'n';
    snprintf(rt.allow_session_id, sizeof(rt.allow_session_id), "%s", own);
    ok = ok && allow_probe_run(&rt, &p, "bash", "command", "rm x", 0) == 'r';
    snprintf(rt.session.id, sizeof(rt.session.id), "%s", own);
    /* MCP tools ask; writes never get a lasting answer; a secret is never saved. */
    ok = ok && allow_probe_run(&rt, &p, "mcp__a__b", "x", "1", FLY_APPROVE_TOOL) == 'y' && p.can_tool && !p.can_exact;
    ok = ok && allow_probe_run(&rt, &p, "mcp__a__b", "x", "2", 0) == 'r' && allow_probe_run(&rt, &p, "mcp__a__c", "x", "1", 0) == 'n';
    ok = ok && allow_probe_run(&rt, &p, "write", "path", "a.c", FLY_APPROVE_TOOL) == 'y' && !p.can_tool && !p.can_exact;
    ok = ok && allow_probe_run(&rt, &p, "write", "path", "b.c", 0) == 'n';
    /* script is a mutating tool: it asks in ask mode and cannot be saved as a tool rule. */
    ok = ok && allow_probe_run(&rt, &p, "script", "source", "int main(void){return 0;}", 0) == 'n';
    ok = ok && allow_probe_run(&rt, &p, "script", "source", "int main(void){return 0;}", FLY_APPROVE_ONCE) == 'y' && !p.can_tool && !p.can_exact;
    ok = ok && allow_probe_run(&rt, &p, "bash", "command", "curl -u bob:hunter2 https://x.io", FLY_APPROVE_EXACT) == 'y' && !p.can_exact;
    ok = ok && allow_probe_run(&rt, &p, "bash", "command", "curl -u bob:hunter2 https://x.io", 0) == 'n';
    /* tool_allow used to match its text anywhere in the input. */
    ok = ok && allow_probe_run(&rt, &p, "bash", "command", "git push origin", 0) == 'r' && allow_probe_run(&rt, &p, "bash", "command", "echo git push > x", 0) == 'n';
    ok = ok && allow_probe_run(&rt, &p, "write", "path", "docs/a.md", 0) == 'r' && allow_probe_run(&rt, &p, "write", "path", "docs/../a.c", 0) == 'n' &&
         allow_probe_run(&rt, &p, "write", "path", "src/docs/a", 0) == 'n';
    rt.tool_mode = 2; /* saved rules and the read-only list are for ask mode */
    ok = ok && allow_probe_run(&rt, &p, "bash", "command", "make test", 0) == 'b' && allow_probe_run(&rt, &p, "bash", "command", "git push", 0) == 'r';
    ok = ok && allow_probe_run(&rt, &p, "script", "source", "int main(void){return 0;}", 0) == 'b';
    /* Auto mode is confined only on request. After a block, the user may let the command run again without the sandbox. */
    rt.tool_mode = 0;
    ok = ok && allow_probe_run(&rt, &p, "bash", "command", "rm x", 0) == 'r' && !p.sandbox && !p.why[0];
#ifdef __APPLE__
    fly_toml_destroy(&rt.config);
    static const char cfg2[] = "sandbox_auto = true\n";
    ok = ok && fly_toml_parse(&rt.config, cfg2, strlen(cfg2), err, sizeof(err)) == FLY_OK;
    ok = ok && allow_probe_run(&rt, &p, "bash", "command", "rm x", 0) == 'r' && p.sandbox && p.told_sandbox && allow_probe_run(&rt, &p, "read", "path", "a", 0) == 'r' && !p.sandbox;
    ok = ok && allow_probe_run(&rt, &p, "script", "source", "int main(void){return 0;}", 0) == 'r' && p.sandbox && p.told_sandbox;
#endif
    fly_arena_t rar;
    fly_arena_init(&rar, 0);
    fly_json_t *rargs = nullptr;
    static const char rjs[] = "{\"command\":\"git push\"}";
    ok = ok && fly_json_parse(&rar, rjs, strlen(rjs), &rargs, nullptr, 0) == FLY_OK;
    p.answer = FLY_APPROVE_NO;
    ok = ok && !rt.tool_env.ask_unconfined(&rt, "c1", rargs) && p.unconfined && !p.can_exact;
    p.answer = FLY_APPROVE_ONCE;
    ok = ok && rt.tool_env.ask_unconfined(&rt, "c1", rargs) && strcmp(p.why, "by you, without the sandbox") == 0;
    fly_arena_destroy(&rar);
    fly_runtime_destroy(&rt);
    return ok;
}

static bool selftest_trust(void) {
    /* Keys: only the chord allows, Esc denies, and typing (incl. held keys) does neither. */
    bool ok = approval_key(SDLK_RETURN, SDL_KMOD_LGUI, false) == 1 && approval_key(SDLK_RETURN, SDL_KMOD_LCTRL, false) == 1 &&
              approval_key(SDLK_ESCAPE, 0, false) == -1 && approval_key(SDLK_RETURN, 0, false) == 0 &&
              approval_key(SDLK_Y, 0, false) == 0 && approval_key(SDLK_RETURN, SDL_KMOD_LGUI, true) == 0 &&
              approval_key(SDLK_RETURN, SDL_KMOD_LGUI | SDL_KMOD_LSHIFT, false) == 0;

    char *d = fly_tool_describe("bash", "{\"command\":\"rm -rf build\"}");
    ok = ok && d && strcmp(d, "rm -rf build") == 0;
    free(d);
    d = fly_tool_describe("edit", "{\"path\":\"a.c\",\"oldText\":\"x\",\"newText\":\"y\"}");
    ok = ok && d && strstr(d, "a.c") && strstr(d, "-x") && strstr(d, "+y");
    free(d);

    gui_app_t *app = calloc(1, sizeof(*app));
    if (!app) return false;
    ui_ev_queue_init(&app->evq, SDL_EVENT_USER);
    ok = ok && pthread_mutex_init(&app->approval_mu, nullptr) == 0 && pthread_cond_init(&app->approval_cv, nullptr) == 0;
    app->approval_sync_init = true;
    for (int i = 0; i < 9; i++) app->approval_ctx[i] = (approval_ctx_t){ .app = app, .slot = i - 1 };

    /* Pane 1 asks first, the main agent waits its turn; stopping pane 1 denies only pane 1. */
    trust_req_t r1 = { .app = app, .slot = 0 }, r2 = { .app = app, .slot = -1 };
    pthread_t t1, t2;
    if (ok && pthread_create(&t1, nullptr, trust_req_main, &r1) == 0) {
        ok = trust_wait_pending(app, 0) && strcmp(app->approval_cwd, "/tmp/repo") == 0;
        bool started = pthread_create(&t2, nullptr, trust_req_main, &r2) == 0;
        app->show_approval = true;
        app->qworkers[0].running = true;
        ok = stop_pane(app, 0) && !app->show_approval && ok;
        (void)pthread_join(t1, nullptr);
        ok = ok && started && !r1.allowed && trust_wait_pending(app, -1);
        app->show_approval = true;
        ok = ok && strcmp(app->approval_prefix, "make test") == 0 && app->approval_can_exact && !app->approval_can_tool;
        resolve_tool_approval(app, FLY_APPROVE_PREFIX | FLY_APPROVE_SESSION);
        if (started) (void)pthread_join(t2, nullptr);
        ok = ok && r2.allowed;
    }
    app->approval_closing = true;
    trust_req_main(&r2);
    ok = ok && !r2.allowed;
    app->qworkers[0].running = false;

    /* Typing goes to the composer unless a Settings field is really focused and visible. */
    app->show_drawer = true;
    app->drawer_mode = 3;
    app->focus = FOCUS_CFG_URL;
    ok = ok && active_edit_field(app).buf == app->cfg_url;
    app->focus = FOCUS_COMPOSER;
    ok = ok && active_edit_field(app).buf == app->input_buf;
    app->focus = FOCUS_CFG_URL;
    app->cfg_tab = 1;
    normalize_focus(app);
    ok = ok && app->focus == FOCUS_COMPOSER;
    app->focus = FOCUS_CFG_MCP;
    app->cfg_tab = 3;
    app->show_drawer = false;
    normalize_focus(app);
    ok = ok && app->focus == FOCUS_COMPOSER;

    /* Background session detach/reattach keeps live blocks isolated per session. */
    fly_runtime_t bgrt = {};
    snprintf(bgrt.session.id, sizeof(bgrt.session.id), "sess-a");
    app->rt = &bgrt;
    app->bg[0].running = true;
    snprintf(app->bg[0].session_id, sizeof(app->bg[0].session_id), "sess-a");
    fly_blocks_push(&app->blocks, FLY_BLK_PROSE, "Assistant", "live-a", false);
    app->active_prose_id = app->blocks.items[0].id;
    bg_detach_current(app);
    ok = ok && app->blocks.count == 0 && app->bg[0].blocks.count == 1 && !app->is_streaming;
    snprintf(bgrt.session.id, sizeof(bgrt.session.id), "sess-b");
    uint32_t *pp = nullptr, *pt = nullptr; bool act = true;
    fly_block_stream_t *tgt = bg_target_blocks(app, "sess-a", &pp, &pt, &act);
    ok = ok && tgt == &app->bg[0].blocks && !act && pp == &app->bg[0].prose_blk_id;
    snprintf(bgrt.session.id, sizeof(bgrt.session.id), "sess-a");
    ok = ok && bg_reattach_current(app) && app->is_streaming && app->blocks.count == 1 &&
         strcmp(app->blocks.items[0].text, "live-a") == 0;
    app->bg[0].running = false;
    app->is_streaming = false;
    fly_blocks_destroy(&app->blocks);
    fly_blocks_destroy(&app->bg[0].blocks);
    app->rt = nullptr;

    /* Deleting a session hides it at once and only removes it when the undo offer ends. */
    fly_runtime_t rt = {};
    fly_session_record_t rec = {};
    if (fly_store_open(":memory:", &rt.store) == FLY_OK && rt.store) {
        app->rt = &rt;
        ok = ok && fly_store_session_create(rt.store, "/tmp", "keep", nullptr, &rec) == FLY_OK &&
             fly_store_session_create(rt.store, "/tmp", "gone", nullptr, &rec) == FLY_OK;
        snprintf(rt.session.id, sizeof(rt.session.id), "keep");
        delete_session_by_id(app, "gone");
        ok = ok && app->session_count == 1 && fly_store_session_get(rt.store, "gone", &rec) == FLY_OK;
        undo_commit(app);
        ok = ok && fly_store_session_get(rt.store, "gone", &rec) != FLY_OK;
        fly_store_close(rt.store);
    } else {
        ok = false;
    }

    /* Merge brings over commits, edits and new files, even from a subfolder; pending counts what Drop would lose. */
    char dir[128], sub[160], cmd[1400], wtp[512], wtb[64], err[256] = "";
    snprintf(dir, sizeof(dir), "/tmp/fly_selftest_wt_%ld", (long)getpid());
    snprintf(sub, sizeof(sub), "%s/sub", dir);
    snprintf(cmd, sizeof(cmd), "rm -rf '%s' && mkdir -p '%s' && cd '%s' && git init -q && git config user.email t@t && "
             "git config user.name t && echo a > a.txt && echo s > sub/s.txt && git add -A && git commit -q -m init", dir, sub, dir);
    ok = ok && system(cmd) == 0 &&
         fly_worktree_create(dir, "t2", wtp, sizeof(wtp), wtb, sizeof(wtb), err, sizeof(err)) == FLY_OK;
    if (ok) {
        size_t files = 0, commits = 0;
        snprintf(cmd, sizeof(cmd), "cd '%s' && echo c > c.txt && git add c.txt && git commit -q -m c && echo b >> a.txt && echo n > new.txt", wtp);
        ok = system(cmd) == 0 && fly_worktree_pending(dir, wtp, wtb, &files, &commits) == FLY_OK && files == 2 && commits == 1 &&
             fly_worktree_apply(sub, wtp, wtb, err, sizeof(err)) == FLY_OK;
        snprintf(cmd, sizeof(cmd), "cd '%s' && test -f c.txt && test -f new.txt && grep -q b a.txt", dir);
        ok = ok && system(cmd) == 0 && fly_worktree_remove(dir, wtp, wtb, err, sizeof(err)) == FLY_OK;
    }
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
    (void)system(cmd);

    pthread_mutex_destroy(&app->approval_mu);
    pthread_cond_destroy(&app->approval_cv);
    ui_ev_queue_destroy(&app->evq);
    free(app->sessions);
    fly_blocks_destroy(&app->blocks);
    free(app);
    return ok;
}

static bool empty_screen_visible(const gui_app_t *app) {
    return app->blocks.count == 0 && !app->show_favorites && !app->grid_2x2 && !(app->show_drawer && app->drawer_max);
}

/* Setup buttons and starter prompts. The folder button is handled in the event loop. */
static bool empty_screen_click(gui_app_t *app) {
    if (Clay_PointerOver(CLAY_ID("TryTour"))) {
        submit_prompt(app, "/tour");
        return true;
    }
    bool explain = Clay_PointerOver(CLAY_ID("TryExplain")), review = Clay_PointerOver(CLAY_ID("TryReview"));
    if (explain || review) {
        if (strcmp(app->rt->cwd, "/") == 0) snprintf(app->status_msg, sizeof(app->status_msg), "Choose a folder first");
        else submit_prompt(app, explain ? "Explain what this project does, how it is organized and where to start reading. Don't change anything."
                                        : "Review my uncommitted changes. List bugs and risks first, with file and line. Don't change anything.");
        return true;
    }
    for (int k = 0; k < FLY_DISCOVER_COUNT; k++) {
        if (!Clay_PointerOver(CLAY_IDI("Discover", (uint32_t)k))) continue;
        if (strcmp(k_discover[k].cmd, "!") == 0) {
            composer_replace(app, "!");
            snprintf(app->status_msg, sizeof(app->status_msg), "Type a command. Right arrow or Tab takes the grey suggestion");
        } else {
            submit_prompt(app, k_discover[k].cmd);
        }
        return true;
    }
    if (!setup_visible(app)) return false;
    bool test = Clay_PointerOver(CLAY_ID("SetupTest"));
    if (test || Clay_PointerOver(CLAY_ID("SetupModel"))) {
        app->cfg_tab = 0;
        if (!settings_open(app)) open_config_modal(app); /* already open: keep unsaved edits */
        if (test) start_cfg_model_test(app);
        return true;
    }
    for (int i = 0; i < 3; i++) {
        if (Clay_PointerOver(CLAY_IDI("SetupMode", (uint32_t)i))) return set_tool_mode(app, k_setup_modes[i]);
    }
    return false;
}

int fly_mode_gui_run(fly_runtime_t *rt) {
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        fprintf(stderr, "fly: SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }

    SDL_Window *window = SDL_CreateWindow("fly", 1360, 820,
                                          SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (!window) {
        fprintf(stderr, "fly: SDL_CreateWindow failed: %s\n", SDL_GetError());
        SDL_Quit();
        return 1;
    }
    (void)fly_icon_apply_window(window);

    gui_app_t app;
    memset(&app, 0, sizeof(app));
    app.rt = rt;
    app.window = window;
    app.sidebar_tab = 2; /* Default left drawer tab: Sessions */
    if (!getcwd(app.launch_cwd, sizeof(app.launch_cwd))) app.launch_cwd[0] = '\0';
    if (strcmp(rt->cwd, "/") == 0) {
        char last_ws[1024] = { 0 };
        if (load_last_workspace_dir(last_ws, sizeof(last_ws)) && fly_runtime_set_cwd(rt, last_ws) == FLY_OK) {
            snprintf(app.launch_cwd, sizeof(app.launch_cwd), "%s", rt->cwd);
        }
    }
    app.show_sidebar = false;
    pane_sizes_load(&app);
    app.tour_done_mask = fly_tour_load_progress();
    app.mode_chosen = fly_toml_get_str(&rt->config, "tool_mode", "")[0] != '\0';
    app.drag_split_idx = -1;
    app.hover_split_idx = -1;
    app.theme_mode = parse_theme_mode(fly_toml_get_str(&rt->config, "theme", "system"));
    app.style_vibe = parse_style_vibe(fly_toml_get_str(&rt->config, "style", "crisp"));
    snprintf(g_theme_save_str, sizeof(g_theme_save_str), "%s", theme_mode_name(app.theme_mode));
    snprintf(g_style_save_str, sizeof(g_style_save_str), "%s", style_vibe_name(app.style_vibe));
    app.syntax_theme = fly_syntax_theme_parse(fly_toml_get_str(&rt->config, "syntax_theme", "auto"));
    snprintf(g_syntax_save_str, sizeof(g_syntax_save_str), "%s", fly_syntax_theme_name(app.syntax_theme));
    g_zoom_save = zoom_clamp((float)fly_toml_get_float(&rt->config, "zoom", 1.0));
    app.zoom = g_zoom_save;
    history_load(&app.history, rt->store, rt->db_path);
    resolve_theme(&app);
    app.auto_scroll = true;
    app.stream_follow = true;
    for (int s = 0; s < 4; s++) app.pane_follow[s] = true;
    app.focus = FOCUS_COMPOSER;
    app.window_focused = true;
    app.drag_scroll_idx = -1;
    caret_reset(&app);
    snprintf(app.status_msg, sizeof(app.status_msg), "Ready");
    FLY_LOGI("gui", "started cwd=%s provider=%s model=%s", rt->cwd, rt->provider_buf, rt->model_buf);

    app.dpi = SDL_GetWindowDisplayScale(window);
    if (app.dpi < 0.5f) app.dpi = 1.0f;
    SDL_GetWindowSize(window, &app.win_w, &app.win_h);

    if (!fly_text_init(&app.te, app.dpi) ||
        !fly_gpu_init(&app.gpu, window) ||
        !fly_clay_init(&app.clay, &app.te, (float)app.win_w, (float)app.win_h, draw_custom_viz)) {
        fly_clay_destroy(&app.clay);
        fly_gpu_destroy(&app.gpu);
        fly_text_destroy(&app.te);
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }

    uint32_t ev_agent = SDL_RegisterEvents(1);
    ui_ev_queue_init(&app.evq, ev_agent);
#ifdef __APPLE__
    fly_macos_menu_install(on_macos_menu_action, &app);
#endif
    app.changes_mu_init = (pthread_mutex_init(&app.changes_mu, nullptr) == 0);
    app.models_mu_init = (pthread_mutex_init(&app.models_mu, nullptr) == 0);
    refresh_workspace_changes(&app);
    if (fly_cancel_init(&app.title_cancel) == FLY_OK) app.title_cancel_init = true;
    if (pthread_mutex_init(&app.approval_mu, nullptr) == 0 &&
        pthread_cond_init(&app.approval_cv, nullptr) == 0) {
        app.approval_sync_init = true;
        for (int ai = 0; ai < 9; ai++) app.approval_ctx[ai] = (approval_ctx_t){ .app = &app, .slot = ai - 1 };
        rt->approve_tool_fn = gui_approve_tool_cb;
        rt->tool_allowed_fn = gui_tool_allowed_cb;
        rt->approve_tool_ctx = &app.approval_ctx[0];
    }
    app.cur_arrow = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_DEFAULT);
    app.cur_ibeam = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_TEXT);
    app.cur_hand  = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_POINTER);
    app.cur_ew    = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_EW_RESIZE);
    app.cur_ns    = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_NS_RESIZE);
    app.cur_active = app.cur_arrow;
    {
        uint32_t icon_px = (uint32_t)lroundf(16.0f * app.dpi);
        if (icon_px < 16) icon_px = 16;
        for (int ii = 0; ii < FLY_ICON_COUNT; ii++) {
            uint8_t *ir = nullptr;
            if (fly_svg_rasterize_icon((fly_ui_icon_id_t)ii, icon_px, &ir) && ir) {
                app.ui_icons[ii] = fly_gpu_create_image_rgba(&app.gpu, ir, icon_px, icon_px);
                free(ir);
            }
        }
    }
    fly_blocks_init(&app.blocks);
    register_gui_tools(&app);
    fly_runtime_set_event_hook(rt, gui_agent_event_cb, &app);
    refresh_sessions(&app);
    refresh_favorites(&app);

    /* Load existing entries if opened with --continue or --session, or restore hot-reload snapshot. */
    if (!restore_reload_state(&app) && rt->session.leaf_id[0] != '\0') {
        load_session_blocks(&app, rt->session.id);
    }

    /* Prime the flicker-free ext/ C manifest watcher (baseline mtimes). */
    {
        fly_hot_mod_spec_t prime_dummy[4];
        (void)fly_hot_reload_poll_changes(nullptr, nullptr, prime_dummy, 4);
        app.last_hot_poll_ms = fly_monotonic_ms();
    }

    SDL_StartTextInput(window);
    bool running = true;
    bool dirty = true;
    float mx = 0.0f, my = 0.0f;
    float wheel_x = 0.0f;
    float wheel_y = 0.0f;
    bool mouse_down = false;

    while (running) {
        /* Lightweight 500ms poll for added/edited ext/ C modules in fly.modules (flicker-free .dylib reload). */
        if (!app.is_streaming && !any_bg_running(&app) && !any_quad_running(&app) && !app.hot_mod_running) {
            uint64_t now_ms = fly_monotonic_ms();
            if (now_ms - app.last_hot_poll_ms >= 500u) {
                app.last_hot_poll_ms = now_ms;
                fly_hot_mod_spec_t changed[4];
                if (fly_hot_reload_poll_changes(nullptr, nullptr, changed, 4) > 0) {
                    start_hot_mod_reload(&app, changed[0].sym, changed[0].rel_path);
                    dirty = true;
                }
            }
        }
        if (app.undo.kind != UNDO_NONE && fly_monotonic_ms() >= app.undo.until_ms) {
            undo_commit(&app);
            dirty = true;
        }
        if (app.copy_flash_kind != COPY_FLASH_NONE && fly_monotonic_ms() >= app.copy_flash_until_ms) {
            app.copy_flash_kind = COPY_FLASH_NONE;
            dirty = true;
        }
        if (dirty) {
            drain_agent_events(&app);
            normalize_focus(&app);
            ghost_update(&app);
            if (app.pending_exec_restart) { running = false; break; }
            SDL_GetWindowSize(window, &app.win_w, &app.win_h);
            app.dpi = SDL_GetWindowDisplayScale(window);
            if (app.dpi < 0.5f) app.dpi = 1.0f;
            /* Zoom: lay out a smaller window, then draw it at a higher scale. */
            app.win_w = (int)lroundf((float)app.win_w / app.zoom);
            app.win_h = (int)lroundf((float)app.win_h / app.zoom);
            app.dpi *= app.zoom;
            fly_text_set_dpi_scale(&app.te, app.dpi);
            Clay_SetLayoutDimensions((Clay_Dimensions){ (float)app.win_w, (float)app.win_h });
            Clay_SetPointerState((Clay_Vector2){ mx, my }, mouse_down);
            /* Clay v0.14 multiplies scrollDelta internally by 10.0f — keep gain natural for macOS trackpad/mouse. */
            float wx = wheel_x, wy = wheel_y;
            if (wy > 12.0f) wy = 12.0f;
            if (wy < -12.0f) wy = -12.0f;
            if (wx > 12.0f) wx = 12.0f;
            if (wx < -12.0f) wx = -12.0f;
            Clay_UpdateScrollContainers(false, (Clay_Vector2){ wx, wy }, 0.016f);
            wheel_x = 0.0f;
            wheel_y = 0.0f;

            app.frames++;
            bool scroll_moved = false;
            Clay_RenderCommandArray cmds = layout_frame(&app, &scroll_moved);

            fly_gpu_begin_frame(&app.gpu, (float)app.win_w, (float)app.win_h, app.dpi);
            fly_clay_render(&app.clay, &app.gpu, cmds);
            /* Pass 2: Soft SDF drop shadows, composer focus glow & streaming pulse */
            {
                bool lt = app.theme_is_light;
                bool wm = (app.style_vibe == 1);
                fly_rgba_t sh_col = lt
                    ? (fly_rgba_t){ 0.08f, 0.07f, 0.06f, 0.16f }
                    : (fly_rgba_t){ 0.0f, 0.0f, 0.0f, 0.42f };
                /* Calm subtle shadow on ComposerRow instead of heavy colored glow. */
                if (app.focus == FOCUS_COMPOSER) {
                    Clay_ElementData cbd = Clay_GetElementData(CLAY_ID("ComposerRow"));
                    if (cbd.found) {
                        fly_rgba_t soft_sh = lt
                            ? (fly_rgba_t){ 0.08f, 0.07f, 0.06f, 0.08f }
                            : (fly_rgba_t){ 0.0f, 0.0f, 0.0f, 0.28f };
                        fly_gpu_push_shadow(&app.gpu, cbd.boundingBox.x, cbd.boundingBox.y + 2.0f,
                                            cbd.boundingBox.width, cbd.boundingBox.height, 14.0f, 12.0f, 0.0f, soft_sh);
                    }
                }
                /* Only draw shadows for floating overlays actually emitted in THIS frame's render commands
                 * (Clay_GetElementData retains stale bounds when a popup isn't emitted, e.g. SlashPopup with 0 matches). */
                static const char *const k_floats[] = {
                    "SlashPopup",
                    "FilePopup",
                    "PaletteOverlay",
                    "FindBar",
                    "ModelsOverlay",
                    "ConfirmOverlay",
                    "UndoToast",
                    "ExportOverlay",
                    "ApprovalOverlay",
                    "MoreMenu",
                    "ContextMenu",
                    "SessionCtxMenu",
                    "RenameOverlay",
                };
                uint32_t float_ids[sizeof(k_floats) / sizeof(k_floats[0])];
                for (size_t fi = 0; fi < sizeof(k_floats) / sizeof(k_floats[0]); fi++) {
                    float_ids[fi] = Clay_GetElementId((Clay_String){ .isStaticallyAllocated = true, .length = (int32_t)strlen(k_floats[fi]), .chars = k_floats[fi] }).id;
                }
                for (int32_t ci = 0; ci < cmds.length; ci++) {
                    const Clay_RenderCommand *rc = &cmds.internalArray[ci];
                    if (rc->commandType != CLAY_RENDER_COMMAND_TYPE_RECTANGLE || rc->boundingBox.width <= 10.0f) continue;
                    for (size_t fi = 0; fi < sizeof(k_floats) / sizeof(k_floats[0]); fi++) {
                        if (float_ids[fi] != 0 && rc->id == float_ids[fi]) {
                            fly_gpu_push_shadow(&app.gpu, rc->boundingBox.x, rc->boundingBox.y + 4.0f,
                                                rc->boundingBox.width, rc->boundingBox.height, 12.0f, 22.0f, 0.0f, sh_col);
                            float_ids[fi] = 0;
                            break;
                        }
                    }
                }
                bool reduced_motion = fly_toml_get_bool(&app.rt->config, "reduced_motion", false);
                if ((app.is_streaming || any_bg_running(&app) || any_quad_running(&app)) && !reduced_motion) {
                    Clay_ElementData tbd = Clay_GetElementData(CLAY_ID("SessionTitleBtn"));
                    if (tbd.found) {
                        float t = (float)SDL_GetTicks() * 0.0045f;
                        float pa = 0.45f + 0.50f * (0.5f + 0.5f * sinf(t));
                        fly_rgba_t dot_c = wm ? (fly_rgba_t){ 0.85f, 0.54f, 0.34f, pa } : (fly_rgba_t){ 0.35f, 0.66f, 1.0f, pa };
                        fly_rgba_t no_b = { 0, 0, 0, 0 };
                        fly_gpu_push_box(&app.gpu, tbd.boundingBox.x + tbd.boundingBox.width + 4.0f,
                                         tbd.boundingBox.y + tbd.boundingBox.height * 0.5f - 4.0f, 8.0f, 8.0f, 4, 4, 4, 4, dot_c, no_b, 0, 0, 0, 0);
                    }
                }
            }
            draw_selection_overlay(&app);
            draw_copy_flash_overlay(&app);
            draw_links_overlay(&app);
            draw_scrollbars_overlay(&app);
            draw_caret_overlay(&app);
            fly_rgba_t clear_c = (app.style_vibe == 1)
                ? (app.theme_is_light ? (fly_rgba_t){ 0.969f, 0.957f, 0.933f, 1.0f } : (fly_rgba_t){ 0.090f, 0.086f, 0.078f, 1.0f })
                : (app.theme_is_light ? (fly_rgba_t){ 0.965f, 0.973f, 0.984f, 1.0f } : (fly_rgba_t){ 0.055f, 0.063f, 0.078f, 1.0f });
            fly_gpu_end_frame(&app.gpu, &app.te, clear_c);

            /* Anchor IME candidate window to real HarfBuzz caret position. */
            const fly_shaped_line_t *cl = fly_text_shape(&app.te, app.input_buf, app.input_len, FLY_FONT_MONO, 14);
            float cx = fly_text_caret_x(cl, app.input_caret);
            Clay_ElementData ime_box = Clay_GetElementData(CLAY_ID("ComposerBox"));
            int base_x = ime_box.found ? (int)(ime_box.boundingBox.x + FLY_COMPOSER_PAD_X) : 32;
            SDL_Rect ime_rect = { (int)(((float)base_x + cx) * app.zoom), (int)((float)(app.win_h - 56) * app.zoom), 200, 32 };
            SDL_SetTextInputArea(window, &ime_rect, 0);
            dirty = scroll_moved;
        }

        /* Demand-driven event wait (530ms caret blink; 33ms pulse while streaming). */
        SDL_Event ev;
        int wait_ms = -1;
        if (app.window_focused) {
            uint64_t elapsed = SDL_GetTicks() - app.caret_last_ms;
            if (elapsed >= 530) {
                app.caret_visible = !app.caret_visible;
                app.caret_last_ms = SDL_GetTicks();
                dirty = true;
                continue;
            }
            wait_ms = (int)(530 - elapsed);
        }
        if (app.copy_flash_kind != COPY_FLASH_NONE && (wait_ms < 0 || wait_ms > 16)) wait_ms = 16;
        if ((app.is_streaming || any_bg_running(&app) || any_quad_running(&app)) && !fly_toml_get_bool(&app.rt->config, "reduced_motion", false) && (wait_ms < 0 || wait_ms > 33)) wait_ms = 33;
        if (fly_hot_reload_supported() && (wait_ms < 0 || wait_ms > 500)) wait_ms = 500;
        if (app.undo.kind != UNDO_NONE && (wait_ms < 0 || wait_ms > 500)) wait_ms = 500;
        bool got_ev = (wait_ms >= 0) ? SDL_WaitEventTimeout(&ev, wait_ms) : SDL_WaitEvent(&ev);
        if (!got_ev) {
            if (app.is_streaming || app.copy_flash_kind != COPY_FLASH_NONE) dirty = true;
            if (app.show_drawer && app.drawer_mode == 4 && fly_log_seq() != app.last_log_seq) {
                app.last_log_seq = fly_log_seq();
                dirty = true;
            }
            if (app.show_drawer && app.drawer_mode == 7 && fly_trace_seq() != app.last_xray_seq) {
                app.last_xray_seq = fly_trace_seq();
                dirty = true;
            }
            if (app.window_focused && SDL_GetTicks() - app.caret_last_ms >= 530) {
                app.caret_visible = !app.caret_visible;
                app.caret_last_ms = SDL_GetTicks();
                dirty = true;
            }
            continue;
        }
        do {
            if (ev.type == ev_agent) {
                dirty = true;
                continue;
            }
            if (ev.type == SDL_EVENT_MOUSE_MOTION) {
                ev.motion.x /= app.zoom;
                ev.motion.y /= app.zoom;
            } else if (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN || ev.type == SDL_EVENT_MOUSE_BUTTON_UP) {
                ev.button.x /= app.zoom;
                ev.button.y /= app.zoom;
            }
            switch (ev.type) {
                case SDL_EVENT_QUIT:
                    running = false;
                    break;
                case SDL_EVENT_SYSTEM_THEME_CHANGED:
                    resolve_theme(&app);
                    dirty = true;
                    break;
                case SDL_EVENT_WINDOW_FOCUS_GAINED:
                    app.window_focused = true;
                    caret_reset(&app);
                    dirty = true;
                    break;
                case SDL_EVENT_WINDOW_FOCUS_LOST:
                    app.window_focused = false;
                    dirty = true;
                    break;
                case SDL_EVENT_WINDOW_RESIZED:
                case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
                case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
                case SDL_EVENT_WINDOW_EXPOSED:
                    dirty = true;
                    break;
                case SDL_EVENT_DROP_FILE:
                    if (ev.drop.data) handle_drop_file(&app, ev.drop.data);
                    dirty = true;
                    break;
                case SDL_EVENT_MOUSE_MOTION:
                    mx = ev.motion.x;
                    my = ev.motion.y;
                    g_mouse_x = mx;
                    g_mouse_y = my;
                    if (mouse_down && app.drag_split_idx >= 0) split_drag(&app, mx, my);
                    if (mouse_down && app.drag_scroll_idx >= 0 && app.drag_scroll_idx < 3) {
                        scrollbar_info_t *sb = &app.scrollbars[app.drag_scroll_idx];
                        if (sb->visible) {
                            Clay_ScrollContainerData sc = Clay_GetScrollContainerData(sb->id);
                            if (sc.found && sc.scrollPosition) {
                                float span = fmaxf(1.0f, sb->track_h - sb->thumb_h);
                                float rel = (my - app.drag_scroll_grab_y - sb->track_y) / span;
                                if (rel < 0.0f) rel = 0.0f;
                                if (rel > 1.0f) rel = 1.0f;
                                sc.scrollPosition->y = -rel * sb->max_scroll;
                            }
                        }
                    }
                    if (mouse_down && app.sel_dragging && app.sel_active) {
                        const fly_ui_block_t *sb = fly_blocks_find(&app.blocks, app.sel_block_id);
                        if (sb && sb->text) {
                            const sel_line_rec_t *best = nullptr;
                            float best_d = 1e9f;
                            for (size_t i = 0; i < app.sel_line_count; i++) {
                                const sel_line_rec_t *r = &app.sel_lines[i];
                                if (r->block_id != app.sel_block_id || r->h <= 0.0f) continue;
                                float d = (my < r->y) ? (r->y - my) : ((my > r->y + r->h) ? (my - (r->y + r->h)) : 0.0f);
                                if (d < best_d) { best_d = d; best = r; if (d == 0.0f) break; }
                            }
                            if (best) {
                                size_t lln = best->line_end - best->line_start;
                                size_t rel = 0;
                                if (lln > 0) {
                                    const fly_shaped_line_t *sl = fly_text_shape(&app.te, sb->text + best->line_start, lln, best->font_id, best->font_size);
                                    rel = fly_text_hit_test(sl, sb->text + best->line_start, lln, mx - best->x);
                                }
                                app.sel_end_byte = best->line_start + rel;
                            }
                        }
                    }
                    if (mouse_down && app.dragging_slider && app.dragging_slider->track_w > 1.0f) {
                        float norm = (mx - app.dragging_slider->track_x) / app.dragging_slider->track_w;
                        fly_widget_slider_set_norm(app.dragging_slider, norm);
                    }
                    for (size_t i = 0; i < app.blocks.count; i++) {
                        if (app.blocks.items[i].kind == FLY_BLK_GRAPH && app.blocks.items[i].viz_data) {
                            fly_viz_graph_handle_pointer((fly_viz_graph_t *)app.blocks.items[i].viz_data, mx, my, mouse_down, false, false);
                        }
                    }
                    update_cursor(&app, mx, my);
                    dirty = true;
                    break;
                case SDL_EVENT_MOUSE_WHEEL:
                    /* Clay multiplies scrollDelta by 10 internally (~16 px/unit gives calm, natural macOS scrolling). */
                    if (app.show_palette) {
                        palette_move(&app, ev.wheel.y > 0.0f ? -1 : 1);
                        dirty = true;
                        break;
                    }
                    if (ev.wheel.y > 0.0f) {
                        if (Clay_PointerOver(CLAY_ID("Stream"))) { app.stream_follow = false; app.auto_scroll = false; }
                        for (int s = 0; s < 4; s++) {
                            if (Clay_PointerOver(CLAY_IDI("PaneBody", (uint32_t)s))) app.pane_follow[s] = false;
                        }
                    }
                    wheel_x += ev.wheel.x * 1.6f;
                    wheel_y += ev.wheel.y * 1.6f;
                    dirty = true;
                    break;
                case SDL_EVENT_MOUSE_BUTTON_DOWN:
                    mx = ev.button.x;
                    my = ev.button.y;
                    app.mouse_down_x = mx;
                    app.mouse_down_y = my;
                    mouse_down = (ev.button.button == SDL_BUTTON_LEFT);
                    caret_reset(&app);

                    if (app.show_confirm) {
                        if (Clay_PointerOver(CLAY_ID("ConfirmOk"))) confirm_run(&app);
                        else if (Clay_PointerOver(CLAY_ID("ConfirmCancel")) || !Clay_PointerOver(CLAY_ID("ConfirmOverlay"))) app.show_confirm = false;
                        dirty = true;
                        break;
                    }
                    /* Clicks outside the approval card still work, so you can stop the agent or look around first. */
                    if (app.show_approval && Clay_PointerOver(CLAY_ID("ApprovalOverlay"))) {
                        if (Clay_PointerOver(CLAY_ID("ApproveAllow"))) resolve_tool_approval(&app, FLY_APPROVE_ONCE);
                        else if (Clay_PointerOver(CLAY_ID("ApproveDeny"))) resolve_tool_approval(&app, FLY_APPROVE_NO);
                        else if (Clay_PointerOver(CLAY_ID("ApproveScope"))) app.approval_session_only = !app.approval_session_only;
                        else {
                            int scope = app.approval_session_only ? FLY_APPROVE_SESSION : 0;
                            if (app.approval_can_exact && Clay_PointerOver(CLAY_ID("ApproveExact"))) resolve_tool_approval(&app, FLY_APPROVE_EXACT | scope);
                            else if (app.approval_prefix[0] && Clay_PointerOver(CLAY_ID("ApprovePrefix"))) resolve_tool_approval(&app, FLY_APPROVE_PREFIX | scope);
                            else if (app.approval_can_tool && Clay_PointerOver(CLAY_ID("ApproveTool"))) resolve_tool_approval(&app, FLY_APPROVE_TOOL | scope);
                        }
                        dirty = true;
                        break;
                    }
                    if (app.undo.kind != UNDO_NONE && Clay_PointerOver(CLAY_ID("UndoToast"))) {
                        if (Clay_PointerOver(CLAY_ID("UndoBtn"))) undo_run(&app);
                        dirty = true;
                        break;
                    }

                    /* Right-click menu for sessions in the palette and for stream blocks */
                    if (ev.button.button == SDL_BUTTON_RIGHT) {
                        app.show_sess_ctx = false;
                        if (app.show_palette) {
                            palette_item_t pit[FLY_PALETTE_MAX];
                            int pn = collect_palette_items(&app, pit, FLY_PALETTE_MAX);
                            for (int i = app.palette_top; i < pn && i < app.palette_top + FLY_PALETTE_ROWS; i++) {
                                if (strncmp(pit[i].cmd, "@sess:", 6) != 0 || !Clay_PointerOver(CLAY_IDI("PaletteRow", (uint32_t)i))) continue;
                                app.palette_sel = i;
                                app.show_sess_ctx = true;
                                app.show_ctx_menu = false;
                                snprintf(app.sess_ctx_id, sizeof(app.sess_ctx_id), "%s", pit[i].cmd + 6);
                                app.sess_ctx_x = mx;
                                app.sess_ctx_y = my;
                                break;
                            }
                        } else if (app.show_sidebar && app.sidebar_tab == 2 && Clay_PointerOver(CLAY_ID("SessionsList"))) {
                            sess_side_item_t items[SESS_ITEM_CAP];
                            size_t total = sessions_sidebar_items(&app, items, SESS_ITEM_CAP);
                            for (size_t i = app.sessions_first; i < app.sessions_end && i < total; i++) {
                                if (items[i].kind != SESS_IT_LOCAL) continue;
                                if (!Clay_PointerOver(CLAY_IDI("SessionRow", (uint32_t)i))) continue;
                                app.show_sess_ctx = true;
                                app.show_ctx_menu = false;
                                snprintf(app.sess_ctx_id, sizeof(app.sess_ctx_id), "%s", app.sessions[items[i].idx].id);
                                app.sess_ctx_x = mx;
                                app.sess_ctx_y = my;
                                break;
                            }
                        }
                        if (!app.show_export && !app.show_palette && !app.show_rename) {
                            if (!app.show_favorites) {
                                uint32_t hit_id = 0;
                                for (size_t i = 0; i < app.blocks.count; i++) {
                                    if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("BlockCard"), app.blocks.items[i].id))) {
                                        hit_id = app.blocks.items[i].id;
                                        break;
                                    }
                                }
                                if (hit_id != 0) {
                                    app.show_ctx_menu = true;
                                    app.show_sess_ctx = false;
                                    app.ctx_block_id = hit_id;
                                    app.ctx_x = mx;
                                    app.ctx_y = my;
                                    app.selected_block_id = hit_id;
                                } else {
                                    app.show_ctx_menu = false;
                                }
                            }
                        }
                        dirty = true;
                        break;
                    }

                    /* Left-click handling while SessionCtxMenu or RenameOverlay is open */
                    if (app.show_sess_ctx) {
                        if (Clay_PointerOver(CLAY_ID("SessCtxRename"))) {
                            open_rename_modal(&app, app.sess_ctx_id);
                        } else if (Clay_PointerOver(CLAY_ID("SessCtxFork"))) {
                            if (!app.is_streaming) {
                                app.show_palette = false;
                                app.focus = FOCUS_COMPOSER;
                                open_session_in_ui(&app, app.sess_ctx_id);
                                if (fly_runtime_fork_session(app.rt, nullptr, 0) == FLY_OK) {
                                    load_session_blocks(&app, app.rt->session.id);
                                    refresh_sessions(&app);
                                    if (app.grid_2x2) snprintf(app.grid_sids[app.grid_active], sizeof(app.grid_sids[0]), "%s", app.rt->session.id);
                                }
                            }
                            app.show_sess_ctx = false;
                        } else if (Clay_PointerOver(CLAY_ID("SessCtxDelete"))) {
                            delete_session_by_id(&app, app.sess_ctx_id);
                            app.show_sess_ctx = false;
                        } else {
                            app.show_sess_ctx = false;
                        }
                        dirty = true;
                        break;
                    }
                    if (app.show_rename) {
                        if (Clay_PointerOver(CLAY_ID("RenameSave"))) {
                            save_rename_modal(&app);
                        } else if (Clay_PointerOver(CLAY_ID("RenameCancel")) || !Clay_PointerOver(CLAY_ID("RenameOverlay"))) {
                            app.show_rename = false;
                            app.focus = FOCUS_COMPOSER;
                            input_sel_clear(&app);
                        }
                        dirty = true;
                        break;
                    }

                    if (app.show_more) {
                        app.show_more = false;
                        if (Clay_PointerOver(CLAY_ID("PaletteBtn"))) {
                            palette_open(&app, "");
                        } else if (Clay_PointerOver(CLAY_ID("ConfigBtn"))) {
                            if (settings_open(&app)) {
                                app.show_drawer = false;
                                app.focus = FOCUS_COMPOSER;
                                input_sel_clear(&app);
                            } else {
                                open_config_modal(&app);
                            }
                        } else if (Clay_PointerOver(CLAY_ID("TourBtn"))) {
                            if (app.show_drawer && app.drawer_mode == 1) {
                                app.show_drawer = false;
                            } else {
                                tour_open(&app);
                            }
                        } else if (Clay_PointerOver(CLAY_ID("DrawerToggle"))) {
                            if (app.show_drawer && app.drawer_mode == 0) {
                                app.show_drawer = false;
                            } else {
                                app.show_drawer = true;
                                app.drawer_mode = 0;
                            }
                        } else if (Clay_PointerOver(CLAY_ID("FavsBtn"))) {
                            app.show_favorites = !app.show_favorites;
                            if (app.show_favorites) {
                                refresh_favorites(&app);
                                app.auto_scroll = false;
                                Clay_ScrollContainerData sc = Clay_GetScrollContainerData(CLAY_ID("Stream"));
                                if (sc.found && sc.scrollPosition) sc.scrollPosition->y = 0.0f;
                            }
                        }
                        dirty = true;
                        break;
                    }
                    /* Left-click handling while ContextMenu is open */
                    if (app.show_ctx_menu) {
                        fly_ui_block_t *cb = fly_blocks_find(&app.blocks, app.ctx_block_id);
                        if (cb && Clay_PointerOver(CLAY_ID("CtxCopy")) && cb->text) {
                            SDL_SetClipboardText(cb->text);
                            copy_flash_start(&app, COPY_FLASH_BLOCK, cb->id, 0, 0);
                            snprintf(app.status_msg, sizeof(app.status_msg), "Copied block");
                        } else if (cb && Clay_PointerOver(CLAY_ID("CtxSaveAs"))) {
                            trigger_block_save_as(&app, cb);
                        } else if (cb && Clay_PointerOver(CLAY_ID("CtxFav")) && cb->text) {
                            toggle_block_favorite(&app, cb);
                        } else if (cb && Clay_PointerOver(CLAY_ID("CtxPin"))) {
                            if (app.pinned_block_id == cb->id) {
                                app.pinned_block_id = 0;
                            } else {
                                app.pinned_block_id = cb->id;
                                app.show_drawer = true;
                                app.drawer_mode = 0;
                            }
                        } else if (cb && cb->kind == FLY_BLK_TABLE && cb->viz_data && Clay_PointerOver(CLAY_ID("CtxChart"))) {
                            fly_viz_chart_t *nc = fly_viz_chart_from_table((const fly_viz_table_t *)cb->viz_data, FLY_CHART_BAR);
                            if (nc) {
                                fly_blocks_push_viz(&app.blocks, FLY_BLK_CHART, nc->title, nc, fly_viz_chart_free);
                                app.auto_scroll = true;
                                snprintf(app.status_msg, sizeof(app.status_msg), "Chart created from table");
                            }
                        } else if (cb && Clay_PointerOver(CLAY_ID("CtxEdit")) && cb->kind == FLY_BLK_USER && cb->text) {
                            if (cb->len >= sizeof(app.edit_fork_text)) {
                                snprintf(app.status_msg, sizeof(app.status_msg), "This prompt is too long to edit here");
                            } else {
                                bool had_draft = app.input_len > 0;
                                composer_replace(&app, cb->text);
                                snprintf(app.edit_fork_text, sizeof(app.edit_fork_text), "%s", cb->text);
                                snprintf(app.status_msg, sizeof(app.status_msg), "%s",
                                         had_draft ? "Editing an earlier prompt. Your draft is kept: press Up" : "Editing an earlier prompt");
                            }
                        } else if (cb && Clay_PointerOver(CLAY_ID("CtxRewind")) && cb->kind == FLY_BLK_USER && cb->text) {
                            if (!app.is_streaming) {
                                char e_id[64] = "", ck_cwd[1024] = "", tree_sha[64] = "";
                                if (app.rt->store &&
                                    fly_store_checkpoint_find_by_text(app.rt->store, app.rt->session.id, cb->text,
                                                                      e_id, ck_cwd, sizeof(ck_cwd), tree_sha) == FLY_OK) {
                                    char rerr[256] = "";
                                    if (rewind_files(&app, ck_cwd, tree_sha, rerr, sizeof(rerr))) {
                                        char *dup = strdup(cb->text);
                                        if (dup) {
                                            if (fly_runtime_fork_before_text(app.rt, dup) == FLY_OK) {
                                                load_session_blocks(&app, app.rt->session.id);
                                                refresh_sessions(&app);
                                            }
                                            composer_replace(&app, dup);
                                            free(dup);
                                        }
                                        snprintf(app.status_msg, sizeof(app.status_msg), "Rewound files + branch to %.10s", tree_sha);
                                    } else {
                                        snprintf(app.status_msg, sizeof(app.status_msg), "Rewind failed: %.120s", rerr);
                                    }
                                } else {
                                    snprintf(app.status_msg, sizeof(app.status_msg), "No checkpoint saved for this turn");
                                }
                            } else {
                                snprintf(app.status_msg, sizeof(app.status_msg), "Stop streaming before rewinding");
                            }
                        } else if (cb && Clay_PointerOver(CLAY_ID("CtxXray")) && cb->kind == FLY_BLK_USER) {
                            app.show_drawer = true;
                            app.drawer_mode = 7;
                            if (app.drawer_w < 480.0f) app.drawer_w = 480.0f;
                            if (!app.xray_sections) app.xray_sections = 0x01u;
                            app.xray_turn_idx = 0;
                            app.xray_open_span = -1;
                            app.last_xray_seq = fly_trace_seq();
                        } else if (cb && Clay_PointerOver(CLAY_ID("CtxFork"))) {
                            if (!app.is_streaming && fly_runtime_fork_session(app.rt, cb->text, 0) == FLY_OK) {
                                load_session_blocks(&app, app.rt->session.id);
                                refresh_sessions(&app);
                                snprintf(app.status_msg, sizeof(app.status_msg), "Forked: %.48s", app.rt->session.name);
                            }
                        } else if (cb && Clay_PointerOver(CLAY_ID("CtxDelete"))) {
                            delete_block_by_id(&app, cb->id);
                        }
                        app.show_ctx_menu = false;
                        dirty = true;
                        break;
                    }

                    if (!app.show_palette && !app.show_models && !app.show_export && jump_latest_visible(&app) &&
                        Clay_PointerOver(CLAY_ID("JumpLatest"))) {
                        app.auto_scroll = true;
                        dirty = true;
                        break;
                    }

                    /* Dividers: drag to resize, double-click for the default size */
                    if (mouse_down && !app.show_export && !app.show_palette) {
                        int sp = split_at(&app, mx, my);
                        if (sp >= 0) {
                            if (ev.button.clicks == 2) {
                                if (sp == 0) app.sidebar_w = SIDEBAR_W;
                                else if (sp == 1) app.drawer_w = DRAWER_W;
                                else if (sp == 2) app.split_x = 0.5f;
                                else app.split_y = 0.5f;
                                pane_sizes_save(&app);
                            } else {
                                app.drag_split_idx = sp;
                            }
                            dirty = true;
                            break;
                        }
                    }

                    /* Scrollbar thumb / track hit-test (Stream, Sidebar, ArtifactDrawer) */
                    bool hit_sb = false;
                    if (!app.show_export && !app.show_palette) {
                        for (int s = 0; s < 3; s++) {
                            scrollbar_info_t *sb = &app.scrollbars[s];
                            if (!sb->visible) continue;
                            if (mx >= sb->track_x - 4.0f && mx <= sb->track_x + 10.0f &&
                                my >= sb->track_y && my <= sb->track_y + sb->track_h) {
                                app.drag_scroll_idx = s;
                                app.auto_scroll = false;
                                if (s == 0) app.stream_follow = false;
                                if (my >= sb->thumb_y && my <= sb->thumb_y + sb->thumb_h) {
                                    app.drag_scroll_grab_y = my - sb->thumb_y;
                                } else {
                                    app.drag_scroll_grab_y = sb->thumb_h * 0.5f;
                                    Clay_ScrollContainerData sc = Clay_GetScrollContainerData(sb->id);
                                    if (sc.found && sc.scrollPosition) {
                                        float span = fmaxf(1.0f, sb->track_h - sb->thumb_h);
                                        float rel = (my - app.drag_scroll_grab_y - sb->track_y) / span;
                                        if (rel < 0.0f) rel = 0.0f;
                                        if (rel > 1.0f) rel = 1.0f;
                                        sc.scrollPosition->y = -rel * sb->max_scroll;
                                    }
                                }
                                hit_sb = true;
                                break;
                            }
                        }
                    }
                    if (hit_sb) {
                        dirty = true;
                        break;
                    }

                    if (app.show_export) {
                        for (int i = 0; i < 4; i++) {
                            if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("ExpFmt"), (uint32_t)i))) {
                                exp_sync_extension(&app, i);
                            }
                        }
                        for (int i = 0; i < 4; i++) {
                            if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("ExpPreset"), (uint32_t)i))) {
                                if (i == 0) {
                                    if (app.launch_cwd[0] && strcmp(app.launch_cwd, "/") != 0) {
                                        snprintf(app.exp_dir, sizeof(app.exp_dir), "%s", app.launch_cwd);
                                        app.exp_dir_len = strlen(app.exp_dir);
                                        app.exp_dir_caret = app.exp_dir_len;
                                        input_sel_clear(&app);
                                    } else {
                                        exp_set_dir_preset(&app, "");
                                    }
                                } else if (i == 1) {
                                    exp_set_dir_preset(&app, "");
                                } else if (i == 2) {
                                    exp_set_dir_preset(&app, "Desktop");
                                } else {
                                    exp_set_dir_preset(&app, "Downloads");
                                }
                            }
                        }
                        if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("ExpBrowse")))) {
                            SDL_ShowOpenFolderDialog(on_export_dir_picked, &app, app.window,
                                                     app.exp_dir_len ? app.exp_dir : nullptr, false);
                        } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("ExpDir")))) {
                            app.focus = FOCUS_EXP_DIR;
                            input_sel_clear(&app);
                        } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("ExpName")))) {
                            app.focus = FOCUS_EXP_NAME;
                            input_sel_clear(&app);
                        } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("ExpSave")))) {
                            save_export_modal(&app);
                        } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("ExpCancel"))) ||
                                   !Clay_PointerOver(Clay_GetElementId(CLAY_STRING("ExportOverlay")))) {
                            app.show_export = false;
                            app.focus = FOCUS_COMPOSER;
                            input_sel_clear(&app);
                        }
                    } else if (app.show_drawer && app.drawer_mode == 6 &&
                               Clay_PointerOver(Clay_GetElementId(CLAY_STRING("ArtifactDrawer")))) {
                        if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("MiniAppCloseBtn")))) {
                            app.show_drawer = false;
                        } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("MiniAppRefreshBtn")))) {
                            (void)open_mini_app(&app, app.active_app_name, app.active_app_args, false);
                        } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("MiniAppPinBtn")))) {
                            (void)open_mini_app(&app, app.active_app_name, app.active_app_args, true);
                        } else {
                            size_t acnt = fly_host_ui_widget_count(app.rt ? app.rt->ext_state : nullptr);
                            bool tab_hit = false;
                            for (size_t ai = 0; ai < acnt && ai < 8; ai++) {
                                if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("MiniAppTab"), (uint32_t)ai))) {
                                    const fly_ui_widget_def_t *wd = fly_host_ui_widget_at(app.rt->ext_state, ai);
                                    if (wd && wd->name) (void)open_mini_app(&app, wd->name, "", false);
                                    tab_hit = true;
                                    break;
                                }
                            }
                            if (!tab_hit && app.active_app_tree) {
                                fly_widget_tree_t *wt = app.active_app_tree;
                                for (size_t wi = 0; wi < wt->flat_count; wi++) {
                                    fly_widget_node_t *wn = wt->flat[wi];
                                    uint32_t id_base = 9000u * 1000u + wn->uid;
                                    if (wn->kind == FLY_W_TOGGLE || wn->kind == FLY_W_CHECKBOX) {
                                        if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("WNode"), id_base))) {
                                            wn->bool_val = !wn->bool_val;
                                        }
                                    } else if (wn->kind == FLY_W_SLIDER) {
                                        Clay_ElementId eid = Clay_GetElementIdWithIndex(CLAY_STRING("WNode"), id_base);
                                        if (Clay_PointerOver(eid)) {
                                            Clay_ElementData ed = Clay_GetElementData(eid);
                                            if (ed.found && ed.boundingBox.width > 1.0f) {
                                                wn->track_x = ed.boundingBox.x;
                                                wn->track_w = ed.boundingBox.width;
                                                fly_widget_slider_set_norm(wn, (mx - ed.boundingBox.x) / ed.boundingBox.width);
                                                app.dragging_slider = wn;
                                            }
                                        }
                                    } else if (wn->kind == FLY_W_TABS || wn->kind == FLY_W_CHOICE) {
                                        for (size_t oi = 0; oi < wn->option_count; oi++) {
                                            if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("WOpt"), id_base * 16u + (uint32_t)oi))) {
                                                wn->int_val = (int)oi;
                                            }
                                        }
                                    } else if (wn->kind == FLY_W_BUTTON) {
                                        if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("WNode"), id_base))) {
                                            fly_buf_t ab;
                                            fly_buf_init(&ab);
                                            if (fly_widget_build_action_json(wt, wn->action[0] ? wn->action : wn->label, &ab) == FLY_OK && ab.data) {
                                                snprintf(wt->last_action_json, sizeof(wt->last_action_json), "%s", ab.data);
                                                snprintf(app.status_msg, sizeof(app.status_msg), "app action: %s", wn->action[0] ? wn->action : "submit");
                                                if (wn->submit) {
                                                    submit_prompt(&app, ab.data);
                                                } else {
                                                    (void)dispatch_mini_app_action(&app, &app.active_app_tree, ab.data);
                                                }
                                            }
                                            fly_buf_free(&ab);
                                            break;
                                        }
                                    }
                                }
                            }
                        }
                        dirty = true;
                        break;
                    } else if (app.show_drawer && app.drawer_mode == 7 &&
                               Clay_PointerOver(Clay_GetElementId(CLAY_STRING("ArtifactDrawer")))) {
                        if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("XrayCloseBtn")))) {
                            app.show_drawer = false;
                        } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("XrayModeBtn")))) {
                            bool next = !fly_trace_capture_wire();
                            fly_trace_set_capture_wire(next);
                            snprintf(app.status_msg, sizeof(app.status_msg),
                                     next ? "X-ray: Full wire capture on (redacted)" : "X-ray: Metadata only");
                        } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("XrayPrevBtn")))) {
                            size_t tc = 0;
                            (void)gui_xray_load_turn(&app, app.xray_turn_idx, nullptr, &tc, nullptr);
                            if (tc > 0 && app.xray_turn_idx + 1u < tc) { app.xray_turn_idx++; app.xray_open_span = -1; }
                        } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("XrayNextBtn")))) {
                            if (app.xray_turn_idx > 0) { app.xray_turn_idx--; app.xray_open_span = -1; }
                        } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("XrayCopyBtn")))) {
                            fly_trace_turn_t *tr = calloc(1, sizeof(*tr));
                            if (tr && gui_xray_load_turn(&app, app.xray_turn_idx, tr, nullptr, nullptr)) {
                                fly_buf_t xb;
                                fly_buf_init(&xb);
                                (void)fly_buf_append_fmt(&xb, "Turn #%llu (%s)\n", (unsigned long long)tr->seq, tr->model);
                                if (tr->prompt_hash[0]) (void)fly_buf_append_fmt(&xb, "prompt_hash: %s\n", tr->prompt_hash);
                                if (tr->dropped_spans > 0) (void)fly_buf_append_fmt(&xb, "dropped_spans: %u\n", tr->dropped_spans);
                                for (size_t i = 0; i < tr->span_count; i++) {
                                    const fly_trace_span_t *sp = &tr->spans[i];
                                    (void)fly_buf_append_fmt(&xb, "[%s] %s: %s\n",
                                                             sp->cat == FLY_TRACE_CAT_DECISION ? "DECISION"
                                                             : sp->cat == FLY_TRACE_CAT_WIRE ? "WIRE" : "PERF",
                                                             sp->title, sp->detail);
                                    if (sp->payload) (void)fly_buf_append_fmt(&xb, "%s\n", sp->payload);
                                }
                                if (xb.data) SDL_SetClipboardText(xb.data);
                                fly_buf_free(&xb);
                                copy_flash_start(&app, COPY_FLASH_DRAWER, 0, 0, 0);
                                snprintf(app.status_msg, sizeof(app.status_msg), "Copied X-ray trace");
                            }
                            fly_trace_turn_free(tr);
                            free(tr);
                        } else {
                            bool hit = false;
                            if (!app.xray_sections) app.xray_sections = 0x01u;
                            for (int sec = 0; sec < 3; sec++) {
                                if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("XraySec"), (uint32_t)sec))) {
                                    app.xray_sections ^= (uint8_t)(1u << sec);
                                    hit = true;
                                    break;
                                }
                            }
                            if (!hit) {
                                size_t nsp = 0;
                                fly_trace_turn_t *tr = calloc(1, sizeof(*tr));
                                if (tr && gui_xray_load_turn(&app, app.xray_turn_idx, tr, nullptr, nullptr)) nsp = tr->span_count;
                                fly_trace_turn_free(tr);
                                free(tr);
                                for (size_t i = 0; i < nsp; i++) {
                                    if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("XraySpan"), (uint32_t)i))) {
                                        app.xray_open_span = (app.xray_open_span == (int)i) ? -1 : (int)i;
                                        break;
                                    }
                                }
                            }
                        }
                        dirty = true;
                        break;
                    } else if (app.show_drawer && app.drawer_mode == 5 &&
                               Clay_PointerOver(Clay_GetElementId(CLAY_STRING("ArtifactDrawer")))) {
                        if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("CtxCloseBtn")))) {
                            app.show_drawer = false;
                        } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("CtxCompactBtn")))) {
                            submit_prompt(&app, "/compact");
                        }
                        dirty = true;
                        break;
                    } else if (app.show_drawer && app.drawer_mode == 4 &&
                               Clay_PointerOver(Clay_GetElementId(CLAY_STRING("ArtifactDrawer")))) {
                        if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("LogCloseBtn")))) {
                            app.show_drawer = false;
                        } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("LogClearBtn")))) {
                            fly_log_clear();
                            snprintf(app.status_msg, sizeof(app.status_msg), "Logs cleared");
                        } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("LogCopyBtn")))) {
                            fly_log_entry_t logs[FLY_LOG_RING_CAP];
                            size_t lcnt = fly_log_snapshot(logs, FLY_LOG_RING_CAP);
                            fly_buf_t lb;
                            fly_buf_init(&lb);
                            for (size_t i = lcnt; i > 0; i--) {
                                const fly_log_entry_t *le = &logs[i - 1u];
                                if (app.log_filter == 1 && le->level < FLY_LOG_WARN) continue;
                                if (app.log_filter == 2 && le->level < FLY_LOG_ERROR) continue;
                                (void)fly_buf_append_fmt(&lb, "[%s][%s] %s\n",
                                                         fly_log_level_str(le->level), le->tag, le->msg);
                            }
                            if (lb.data) SDL_SetClipboardText(lb.data);
                            fly_buf_free(&lb);
                            copy_flash_start(&app, COPY_FLASH_DRAWER, 0, 0, 0);
                            snprintf(app.status_msg, sizeof(app.status_msg), "Copied logs");
                        } else {
                            for (int f = 0; f < 3; f++) {
                                if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("LogFilter"), (uint32_t)f))) {
                                    app.log_filter = f;
                                    break;
                                }
                            }
                        }
                        dirty = true;
                        break;
                    } else if (app.show_remote_dirs && app.remote_conn &&
                               Clay_PointerOver(Clay_GetElementId(CLAY_STRING("RemoteDirOverlay")))) {
                        if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("RemDirClose")))) {
                            app.show_remote_dirs = false;
                        } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("RemDirUp")))) {
                            if (app.remote_dirs.parent[0]) start_remote_op(&app, 4, nullptr, app.remote_dirs.parent, app.remote_dirs_hidden);
                        } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("RemDirHidden")))) {
                            app.remote_dirs_hidden = !app.remote_dirs_hidden;
                            start_remote_op(&app, 4, nullptr, app.remote_dirs.path, app.remote_dirs_hidden);
                        } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("RemDirSelect")))) {
                            if (app.remote_dirs.path[0]) start_remote_op(&app, 3, nullptr, app.remote_dirs.path, false);
                        } else {
                            for (size_t di = 0; di < app.remote_dirs.count; di++) {
                                if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("RemDirRow"), (uint32_t)di))) {
                                    char next[1280];
                                    snprintf(next, sizeof(next), "%s/%s",
                                             strcmp(app.remote_dirs.path, "/") == 0 ? "" : app.remote_dirs.path,
                                             app.remote_dirs.dirs[di].name);
                                    start_remote_op(&app, 4, nullptr, next, app.remote_dirs_hidden);
                                    break;
                                }
                            }
                        }
                        dirty = true;
                        break;
                    } else if (settings_open(&app) &&
                               Clay_PointerOver(Clay_GetElementId(CLAY_STRING("SettingsPage")))) {
                        for (int t = 0; t < 5; t++) {
                            if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("CfgTab"), (uint32_t)t))) {
                                app.cfg_tab = t;
                                app.cfg_pick_target = 0;
                                app.focus = (t == 0) ? FOCUS_CFG_MODEL : (t == 3) ? FOCUS_CFG_MCP : (t == 4) ? FOCUS_CFG_REM_NAME : FOCUS_COMPOSER;
                                input_sel_clear(&app);
                                dirty = true;
                                break;
                            }
                        }
                        if (app.cfg_tab == 4) {
                            for (size_t ri = 0; ri < app.rt->remote_count && ri < 16; ri++) {
                                if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("CfgRemTest"), (uint32_t)ri))) {
                                    start_remote_op(&app, 0, &app.rt->remotes[ri], nullptr, false);
                                    dirty = true;
                                    break;
                                }
                                if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("CfgRemConn"), (uint32_t)ri))) {
                                    bool is_active = (app.remote_conn && strcmp(app.remote_active_name, app.rt->remotes[ri].name) == 0);
                                    if (is_active) remote_disconnect_active(&app);
                                    else start_remote_op(&app, 1, &app.rt->remotes[ri], nullptr, false);
                                    dirty = true;
                                    break;
                                }
                                if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("CfgRemDel"), (uint32_t)ri))) {
                                    if (app.remote_conn && strcmp(app.remote_active_name, app.rt->remotes[ri].name) == 0) {
                                        remote_disconnect_active(&app);
                                    }
                                    (void)fly_runtime_remote_remove(app.rt, ri);
                                    (void)persist_config_toml(app.rt, app.rt->provider_buf, app.rt->model_buf, app.rt->base_url_buf);
                                    snprintf(app.remote_msg, sizeof(app.remote_msg), "Removed SSH server");
                                    app.remote_msg_ok = true;
                                    dirty = true;
                                    break;
                                }
                            }
                            if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("CfgRemName")))) { app.focus = FOCUS_CFG_REM_NAME; input_sel_clear(&app); }
                            else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("CfgRemHost")))) { app.focus = FOCUS_CFG_REM_HOST; input_sel_clear(&app); }
                            else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("CfgRemPort")))) { app.focus = FOCUS_CFG_REM_PORT; input_sel_clear(&app); }
                            else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("CfgRemBin")))) { app.focus = FOCUS_CFG_REM_BIN; input_sel_clear(&app); }
                            else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("CfgRemAdd")))) { add_remote_server(&app); }
                        }
                        if (app.cfg_tab == 2) {
                            static const char *const k_tm[3] = { "auto", "ask", "readonly" };
                            for (int i = 0; i < 3; i++) {
                                if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("CfgToolMode"), (uint32_t)i))) {
                                    (void)set_tool_mode(&app, k_tm[i]);
                                    dirty = true;
                                    break;
                                }
                            }
                        }
                        static const struct { const char *name; int api; const char *url; const char *model; } k_pre[6] = {
                            { "openai",     1, "https://api.openai.com/v1",                        "gpt-4o" },
                            { "openrouter", 1, "https://openrouter.ai/api/v1",                     "openai/gpt-4o-mini" },
                            { "ollama",     1, "http://127.0.0.1:11434/v1",                        "llama3.2" },
                            { "lmstudio",   1, "http://127.0.0.1:1235/v1",                         "local-model" },
                            { "gemini",     1, "https://generativelanguage.googleapis.com/v1beta/openai", "gemini-2.5-flash" },
                            { "unsloth",    1, "http://127.0.0.1:8888/v1",                         "local-model" },
                        };
                        for (size_t pi = 0; pi < app.rt->profile_count && pi < 6; pi++) {
                            if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("CfgSaved"), (uint32_t)pi))) {
                                const fly_provider_profile_t *pp = &app.rt->profiles[pi];
                                snprintf(app.cfg_name, sizeof(app.cfg_name), "%s", pp->name);
                                app.cfg_name_len = strlen(app.cfg_name); app.cfg_name_caret = app.cfg_name_len;
                                app.cfg_provider_idx = (strcmp(pp->api, "openai-completions") == 0) ? 1 : (strcmp(pp->api, "openai-responses") == 0 ? 2 : 0);
                                snprintf(app.cfg_model, sizeof(app.cfg_model), "%s", pp->model);
                                app.cfg_model_len = strlen(app.cfg_model); app.cfg_model_caret = app.cfg_model_len;
                                snprintf(app.cfg_aux, sizeof(app.cfg_aux), "%s", pp->aux_model);
                                app.cfg_aux_len = strlen(app.cfg_aux); app.cfg_aux_caret = app.cfg_aux_len;
                                snprintf(app.cfg_url, sizeof(app.cfg_url), "%s", pp->base_url);
                                app.cfg_url_len = strlen(app.cfg_url); app.cfg_url_caret = app.cfg_url_len;
                                app.cfg_key[0] = '\0'; app.cfg_key_len = 0; app.cfg_key_caret = 0;
                                app.cfg_pick_target = 0;
                                input_sel_clear(&app);
                                start_cfg_models_fetch(&app);
                            }
                        }
                        for (size_t mi = 0; mi < app.rt->mcp_commands_len && mi < 12; mi++) {
                            if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("CfgMcpDel"), (uint32_t)mi))) {
                                (void)fly_runtime_mcp_command_remove(app.rt, mi);
                                (void)persist_config_toml(app.rt, app.rt->provider_buf, app.rt->model_buf, app.rt->base_url_buf);
                                snprintf(app.status_msg, sizeof(app.status_msg), "Removed MCP server");
                                break;
                            }
                        }
                        if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("CfgNewProf")))) {
                            app.cfg_name[0] = '\0'; app.cfg_name_len = 0; app.cfg_name_caret = 0;
                            app.cfg_model[0] = '\0'; app.cfg_model_len = 0; app.cfg_model_caret = 0;
                            app.cfg_url[0] = '\0'; app.cfg_url_len = 0; app.cfg_url_caret = 0;
                            app.cfg_key[0] = '\0'; app.cfg_key_len = 0; app.cfg_key_caret = 0;
                            app.focus = FOCUS_CFG_NAME; input_sel_clear(&app);
                        } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("CfgDelProf"))) && app.cfg_name_len > 0) {
                            char ctitle[96];
                            snprintf(ctitle, sizeof(ctitle), "Delete profile \"%.50s\"?", app.cfg_name);
                            snprintf(app.confirm_arg, sizeof(app.confirm_arg), "%s", app.cfg_name);
                            open_confirm(&app, CONFIRM_DELETE_PROFILE, ctitle, "Its saved API key is deleted too.", "Delete profile");
                        }
                        for (int i = 0; i < 6; i++) {
                            if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("CfgPreset"), (uint32_t)i))) {
                                snprintf(app.cfg_name, sizeof(app.cfg_name), "%s", k_pre[i].name);
                                app.cfg_name_len = strlen(app.cfg_name); app.cfg_name_caret = app.cfg_name_len;
                                app.cfg_provider_idx = k_pre[i].api;
                                snprintf(app.cfg_url, sizeof(app.cfg_url), "%s", k_pre[i].url);
                                app.cfg_url_len = strlen(app.cfg_url); app.cfg_url_caret = app.cfg_url_len;
                                snprintf(app.cfg_model, sizeof(app.cfg_model), "%s", k_pre[i].model);
                                app.cfg_model_len = strlen(app.cfg_model); app.cfg_model_caret = app.cfg_model_len;
                                app.focus = FOCUS_CFG_KEY; input_sel_clear(&app);
                                start_cfg_models_fetch(&app);
                            }
                        }
                        for (int i = 0; i < 3; i++) {
                            if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("CfgProv"), (uint32_t)i))) {
                                app.cfg_provider_idx = i;
                            }
                        }
                        if (app.cfg_pick_target != 0) {
                            char mopt[8][256];
                            const char *q = (app.cfg_pick_target == 1) ? app.cfg_model : app.cfg_aux;
                            int mc = collect_cfg_model_matches(&app, q, mopt, 8);
                            bool picked = false;
                            for (int mi = 0; mi < mc; mi++) {
                                if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("CfgModelOpt"), (uint32_t)mi))) {
                                    if (app.cfg_pick_target == 1) {
                                        snprintf(app.cfg_model, sizeof(app.cfg_model), "%s", mopt[mi]);
                                        app.cfg_model_len = strlen(app.cfg_model);
                                        app.cfg_model_caret = app.cfg_model_len;
                                    } else {
                                        snprintf(app.cfg_aux, sizeof(app.cfg_aux), "%s", mopt[mi]);
                                        app.cfg_aux_len = strlen(app.cfg_aux);
                                        app.cfg_aux_caret = app.cfg_aux_len;
                                    }
                                    app.cfg_pick_target = 0;
                                    picked = true;
                                    break;
                                }
                            }
                            if (picked) { dirty = true; break; }
                        }
                        if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("CfgFetchModels")))) {
                            if (app.cfg_pick_target == 1) {
                                app.cfg_pick_target = 0;
                            } else {
                                app.cfg_pick_target = 1;
                                app.focus = FOCUS_CFG_MODEL;
                                input_sel_clear(&app);
                                start_cfg_models_fetch(&app);
                            }
                            dirty = true;
                            break;
                        }
                        if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("CfgPickAux")))) {
                            if (app.cfg_pick_target == 2) {
                                app.cfg_pick_target = 0;
                            } else {
                                app.cfg_pick_target = 2;
                                app.focus = FOCUS_CFG_AUX;
                                input_sel_clear(&app);
                                if (app.models_count == 0) start_cfg_models_fetch(&app);
                            }
                            dirty = true;
                            break;
                        }
                        if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("CfgName")))) { app.focus = FOCUS_CFG_NAME; input_sel_clear(&app); }
                        else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("CfgModel")))) { app.focus = FOCUS_CFG_MODEL; app.cfg_pick_target = 1; input_sel_clear(&app); }
                        else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("CfgAux")))) { app.focus = FOCUS_CFG_AUX; app.cfg_pick_target = 2; input_sel_clear(&app); }
                        else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("CfgMcpCmd")))) { app.focus = FOCUS_CFG_MCP; input_sel_clear(&app); }
                        else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("CfgMcpAdd")))) {
                            add_mcp_server(&app);
                        } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("CfgMcpReload")))) {
                            size_t conn = 0;
                            fly_status_t rs = fly_runtime_mcp_reload(app.rt, &conn);
                            snprintf(app.status_msg, sizeof(app.status_msg),
                                     rs == FLY_OK ? "MCP reloaded (%zu connected)" : "MCP blocked by trust", conn);
                        }
                        else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("CfgUrl")))) { app.focus = FOCUS_CFG_URL; input_sel_clear(&app); }
                        else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("CfgKey")))) { app.focus = FOCUS_CFG_KEY; input_sel_clear(&app); }
                        else if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("CfgTheme"), 0))) { app.cfg_theme_mode = 0; (void)apply_visuals(&app); }
                        else if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("CfgTheme"), 1))) { app.cfg_theme_mode = 1; (void)apply_visuals(&app); }
                        else if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("CfgTheme"), 2))) { app.cfg_theme_mode = 2; (void)apply_visuals(&app); }
                        else if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("CfgStyle"), 0))) { app.cfg_style_vibe = 0; (void)apply_visuals(&app); }
                        else if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("CfgStyle"), 1))) { app.cfg_style_vibe = 1; (void)apply_visuals(&app); }
                        bool hit_syn = false;
                        for (int si = 0; si < fly_syntax_theme_count(); si++) {
                            if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("CfgSyntax"), (uint32_t)si))) {
                                app.cfg_syntax_theme = si;
                                (void)apply_visuals(&app);
                                hit_syn = true;
                                break;
                            }
                        }
                        if (!hit_syn && app.cfg_tab == 0 && Clay_PointerOver(Clay_GetElementId(CLAY_STRING("CfgTestBtn")))) {
                            start_cfg_model_test(&app);
                            dirty = true;
                            break;
                        }
                        if (!hit_syn && app.cfg_tab == 0 && Clay_PointerOver(Clay_GetElementId(CLAY_STRING("CfgSave")))) { input_sel_clear(&app); save_config_modal(&app); }
                        else if (!hit_syn && Clay_PointerOver(Clay_GetElementId(CLAY_STRING("CfgCancel")))) {
                            if (app.drawer_mode == 3) app.show_drawer = false;
                            app.focus = FOCUS_COMPOSER;
                            input_sel_clear(&app);
                        }
                    } else if (app.show_models) {
                        if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("ModelsRefreshBtn")))) {
                            start_models_fetch(&app, app.rt->provider_buf, app.rt->base_url_buf, app.rt->api_key);
                            dirty = true;
                            break;
                        }
                        model_pick_item_t mitems[48];
                        int mcount = collect_model_pick_items(&app, mitems, 48);
                        int mlim = mcount < 12 ? mcount : 12;
                        bool hit_m = false;
                        for (int i = 0; i < mlim; i++) {
                            if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("ModelRow"), (uint32_t)i))) {
                                apply_model_pick_item(&app, &mitems[i]);
                                hit_m = true;
                                break;
                            }
                        }
                        if (!hit_m && !Clay_PointerOver(Clay_GetElementId(CLAY_STRING("ModelsOverlay")))) {
                            app.show_models = false;
                            app.focus = FOCUS_COMPOSER;
                        }
                    } else if (app.show_palette) {
                        palette_item_t pitems[FLY_PALETTE_MAX];
                        int pcount = collect_palette_items(&app, pitems, FLY_PALETTE_MAX);
                        bool hit_pal = false;
                        for (int i = app.palette_top; i < pcount && i < app.palette_top + FLY_PALETTE_ROWS; i++) {
                            if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("PaletteRow"), (uint32_t)i))) {
                                exec_palette_cmd(&app, pitems[i].cmd);
                                hit_pal = true;
                                break;
                            }
                        }
                        if (!hit_pal && !Clay_PointerOver(Clay_GetElementId(CLAY_STRING("PaletteOverlay")))) {
                            app.show_palette = false;
                            app.focus = FOCUS_COMPOSER;
                        }
                    } else if (file_menu_active(&app) && Clay_PointerOver(Clay_GetElementId(CLAY_STRING("FilePopup")))) {
                        char fq[128] = { 0 };
                        (void)find_at_mention_start(app.input_buf, app.input_caret, fq, sizeof(fq));
                        char fitems[12][128];
                        int fcount = collect_at_files(&app, fq, fitems, 12);
                        for (int i = 0; i < fcount; i++) {
                            if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("FileRow"), (uint32_t)i))) {
                                apply_at_file(&app, fitems[i]);
                                break;
                            }
                        }
                    } else if (slash_menu_active(&app) && Clay_PointerOver(Clay_GetElementId(CLAY_STRING("SlashPopup")))) {
                        slash_item_t sitems[FLY_SLASH_MAX];
                        int scount = collect_slash_items(app.rt, app.input_buf, sitems, FLY_SLASH_MAX);
                        for (int i = 0; i < scount; i++) {
                            if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("SlashRow"), (uint32_t)i))) {
                                apply_slash_item(&app, &sitems[i], true);
                                break;
                            }
                        }
                    } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("SidebarWorkspace")))) {
                        if (app.workspace_count > 0) palette_open(&app, "ws: ");
                        else submit_prompt(&app, "/cwd");
                    } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("SidebarTabOutline")))) {
                        app.sidebar_tab = 0;
                    } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("SidebarTabControl")))) {
                        app.sidebar_tab = 1;
                        app.control_key_cwd[0] = '\0'; /* fresh counts every time the tab is opened */
                        if (!app.control_open) app.control_open = CTRL_TOOLS | CTRL_DEFAULTS;
                    } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("SidebarTabSessions")))) {
                        app.sidebar_tab = 2;
                        refresh_sessions(&app);
                    } else if (control_click(&app)) {
                        /* handled */
                    } else if (sessions_sidebar_click(&app)) {
                        /* handled */
                    } else if (outline_click(&app)) {
                        /* handled */
                    } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("SidebarToggle")))) {
                        app.show_sidebar = !app.show_sidebar;
                    } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("SessionTitleBtn")))) {
                        if (app.rt && app.rt->session.id[0]) open_rename_modal(&app, app.rt->session.id);
                    } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("SessionSearchBtn")))) {
                        palette_open(&app, "session: ");
                    } else if (app.find.open && Clay_PointerOver(Clay_GetElementId(CLAY_STRING("FindBar")))) {
                        if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("FindCloseBtn")))) {
                            app.find.open = false;
                            app.focus = FOCUS_COMPOSER;
                            input_sel_clear(&app);
                        } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("FindNextBtn")))) {
                            uint32_t bid = gui_find_step(&app.find, 1);
                            if (bid > 0) app.scroll_to_block_id = bid;
                        } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("FindPrevBtn")))) {
                            uint32_t bid = gui_find_step(&app.find, -1);
                            if (bid > 0) app.scroll_to_block_id = bid;
                        } else {
                            app.focus = FOCUS_FIND;
                            input_sel_clear(&app);
                        }
                    } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("MoreBtn")))) {
                        app.show_more = true;
                    } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("ChangesBtn")))) {
                        if (app.show_drawer && app.drawer_mode == 2) {
                            app.show_drawer = false;
                        } else {
                            app.show_drawer = true;
                            app.drawer_mode = 2;
                            refresh_workspace_changes(&app);
                        }
                    } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("WsRefreshBtn")))) {
                        refresh_workspace_changes(&app);
                        snprintf(app.status_msg, sizeof(app.status_msg), "%s", app.changes_msg);
                    } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("BranchEditChip")))) {
                        app.edit_fork_text[0] = '\0';
                        snprintf(app.status_msg, sizeof(app.status_msg), "Branch-edit cancelled");
                    } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("FooterCwd")))) {
                        if (app.workspace_count > 0) palette_open(&app, "ws: ");
                        else submit_prompt(&app, "/cwd");
                    } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("FooterGit")))) {
                        if (app.show_drawer && app.drawer_mode == 2) {
                            app.show_drawer = false;
                        } else {
                            app.show_drawer = true;
                            app.drawer_mode = 2;
                            refresh_workspace_changes(&app);
                        }
                    } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("ModelPill")))) {
                        open_models_overlay(&app, app.models_count == 0);
                    } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("QueueBtn"))) && app.is_streaming && app.input_len > 0) {
                        composer_send(&app, true, false);
                    } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("GridToggle")))) {
                        grid_toggle(&app);
                    } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("TourResetBtn")))) {
                        app.tour_done_mask = 0u;
                        app.tour_active_idx = 0u;
                        fly_tour_save_progress(0u);
                        snprintf(app.status_msg, sizeof(app.status_msg), "Tour reset");
                    } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("TourPinnedBtn")))) {
                        app.drawer_mode = 0;
                    } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("DrawerTourBtn")))) {
                        tour_open(&app);
                    } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("TourCloseBtn")))) {
                        app.show_drawer = false;
                    } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("TourTryBtn")))) {
                        tour_run_step(&app, app.tour_active_idx);
                    } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("TourNextBtn")))) {
                        size_t ttot = fly_tour_step_count();
                        if (app.tour_active_idx + 1 < ttot) app.tour_active_idx++;
                    } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("UnpinBtn")))) {
                        app.pinned_block_id = 0;
                    } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("ModePill")))) {
                        submit_prompt(&app, "/mode");
                    } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("ThinkPill")))) {
                        cycle_thinking(&app);
                    } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("CtxPill")))) {
                        submit_prompt(&app, "/ctx");
                    } else if (app.pending_img_count > 0 && Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("PendingImgChip"), 0))) {
                        remove_pending_img(&app, 0);
                    } else if (app.pending_img_count > 1 && Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("PendingImgChip"), 1))) {
                        remove_pending_img(&app, 1);
                    } else if (app.pending_img_count > 2 && Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("PendingImgChip"), 2))) {
                        remove_pending_img(&app, 2);
                    } else if (app.pending_img_count > 3 && Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("PendingImgChip"), 3))) {
                        remove_pending_img(&app, 3);
                    } else if (empty_screen_visible(&app) && empty_screen_click(&app)) {
                        /* handled */
                    } else if (empty_screen_visible(&app) && Clay_PointerOver(Clay_GetElementId(CLAY_STRING("SetupFolder")))) {
                        SDL_ShowOpenFolderDialog(on_workspace_dir_picked, &app, app.window,
                                                 (app.rt->cwd[0] && strcmp(app.rt->cwd, "/") != 0) ? app.rt->cwd : nullptr,
                                                 false);
                    } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("NewSessionBtn")))) {
                        if (app.remote_conn != nullptr) {
                            start_remote_op(&app, 5, nullptr, nullptr, false);
                            dirty = true;
                            break;
                        }
                        bg_detach_current(&app);
                        if (fly_runtime_new_session(app.rt, nullptr, nullptr) == FLY_OK) {
                            clear_blocks_with_textures(&app);
                            if (app.grid_2x2 && app.grid_active >= 0 && app.grid_active < 4) {
                                snprintf(app.grid_sids[app.grid_active], sizeof(app.grid_sids[0]), "%s", app.rt->session.id);
                            }
                            update_window_title(&app);
                            refresh_sessions(&app);
                            snprintf(app.status_msg, sizeof(app.status_msg), "New session");
                        } else {
                            (void)bg_reattach_current(&app);
                        }
                    } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("ComposerBox")))) {
                        if (app.focus != FOCUS_COMPOSER) input_sel_clear(&app);
                        app.focus = FOCUS_COMPOSER;
                    } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("SendStopBtn")))) {
                        if (!stop_active(&app)) {
                            composer_submit(&app);
                        }
                    } else {
                        /* Favorites summary page buttons (when /favorites view is active) */
                        if (app.show_favorites) {
                            if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("FavBackBtn")))) {
                                app.show_favorites = false;
                            }
                            for (size_t fi = 0; fi < app.favorite_count; fi++) {
                                if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("FavJump"), (uint32_t)fi))) {
                                    jump_to_favorite(&app, &app.favorites[fi]);
                                    break;
                                }
                                if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("FavCopy"), (uint32_t)fi))) {
                                    if (app.favorites[fi].full_text) {
                                        SDL_SetClipboardText(app.favorites[fi].full_text);
                                        copy_flash_start(&app, COPY_FLASH_FAV, (uint32_t)fi, 0, 0);
                                        snprintf(app.status_msg, sizeof(app.status_msg), "Copied favorite");
                                    }
                                    break;
                                }
                                if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("FavDel"), (uint32_t)fi))) {
                                    (void)fly_store_fav_remove(app.rt->store, app.favorites[fi].id);
                                    refresh_favorites(&app);
                                    snprintf(app.status_msg, sizeof(app.status_msg), "Removed favorite");
                                    break;
                                }
                            }
                            dirty = true;
                            break;
                        }
                        /* Remove queued follow-up prompt chip */
                        for (size_t qi = 0; qi < app.prompt_queue_len && qi < 4; qi++) {
                            if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("QueueChip"), (uint32_t)qi))) {
                                free(app.prompt_queue[qi]);
                                if (qi + 1u < app.prompt_queue_len) {
                                    memmove(&app.prompt_queue[qi], &app.prompt_queue[qi + 1u],
                                            (app.prompt_queue_len - qi - 1u) * sizeof(char *));
                                }
                                app.prompt_queue_len--;
                                dirty = true;
                                break;
                            }
                        }
                        /* Interactive Tour step selection rows inside ArtifactDrawer */
                        if (app.show_drawer && app.drawer_mode == 1) {
                            size_t ttot = fly_tour_step_count();
                            for (size_t ti = 0; ti < ttot; ti++) {
                                if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("TourStepRow"), (uint32_t)ti))) {
                                    app.tour_active_idx = ti;
                                    break;
                                }
                            }
                        }
                        /* Workspace Changes git panel actions (tabs, worktrees, stage/unstage, revert, commit) */
                        if (app.show_drawer && app.drawer_mode == 2) {
                            for (int wi = 0; wi < 4; wi++) {
                                if (!app.grid_wt_paths[wi][0]) continue;
                                if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("WtMergeBtn"), (uint32_t)wi))) {
                                    merge_worktree(&app, wi);
                                    break;
                                }
                                if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("WtDropBtn"), (uint32_t)wi))) {
                                    confirm_drop_worktree(&app, wi);
                                    break;
                                }
                            }
                            if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("WsTabUnstaged")))) {
                                app.git_show_staged = false;
                            } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("WsTabStaged")))) {
                                app.git_show_staged = true;
                            } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("WsStageAll")))) {
                                start_git_op(&app, GIT_OP_STAGE_ALL, nullptr);
                            } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("GitCommitInput")))) {
                                app.focus = FOCUS_GIT_COMMIT;
                                input_sel_clear(&app);
                            } else if (Clay_PointerOver(Clay_GetElementId(CLAY_STRING("GitCommitBtn")))) {
                                start_git_op(&app, GIT_OP_COMMIT, app.git_commit_buf);
                            }
                            if (!app.git_show_staged) {
                                for (size_t ui = 0; ui < app.git_changes.untracked_count && ui < 12; ui++) {
                                    if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("WsUntrackedStage"), (uint32_t)ui))) {
                                        start_git_op(&app, GIT_OP_STAGE_FILE, app.git_changes.untracked[ui]);
                                        break;
                                    }
                                }
                            }
                            const char *active_diff = app.git_show_staged ? app.git_changes.staged_diff : app.git_changes.unstaged_diff;
                            size_t active_len = app.git_show_staged ? app.git_changes.staged_len : app.git_changes.unstaged_len;
                            if (active_diff && active_len > 0) {
                                const char *cur = active_diff;
                                const char *end = active_diff + active_len;
                                uint32_t hglobal = 0, fidx = 0;
                                bool ws_hit = false;
                                while (cur < end && hglobal < 48 && !ws_hit) {
                                    const char *next = strstr(cur + 1, "\ndiff --git ");
                                    const char *sec_end = next ? (next + 1) : end;
                                    size_t slen = (size_t)(sec_end - cur);
                                    char fpath[512] = "";
                                    (void)fly_diff_extract_path(cur, slen, fpath, sizeof(fpath));
                                    if (fpath[0] && Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("WsFileStage"), fidx))) {
                                        start_git_op(&app, app.git_show_staged ? GIT_OP_UNSTAGE_FILE : GIT_OP_STAGE_FILE, fpath);
                                        ws_hit = true;
                                        break;
                                    }
                                    fidx++;
                                    fly_diff_pair_t *pairs = nullptr;
                                    size_t pcount = 0;
                                    fly_diff_build_split(cur, slen, &pairs, &pcount);
                                    int cur_h = -1;
                                    for (size_t pi = 0; pi < pcount && hglobal < 48; pi++) {
                                        if (!pairs[pi].is_hunk || pairs[pi].hunk_idx == cur_h) continue;
                                        cur_h = pairs[pi].hunk_idx;
                                        uint32_t idx = hglobal++;
                                        if (!app.git_show_staged && Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("WsRevertBtn"), idx))) {
                                            char abs_p[1600];
                                            if (fpath[0] == '/') snprintf(abs_p, sizeof(abs_p), "%s", fpath);
                                            else snprintf(abs_p, sizeof(abs_p), "%s/%s", app.rt->cwd, fpath);
                                            char err[256] = "";
                                            if (fly_diff_apply_hunk(abs_p, cur, slen, cur_h, true, err, sizeof(err))) {
                                                app.changes_hunk_state[idx] = 1;
                                                snprintf(app.status_msg, sizeof(app.status_msg), "Reverted %s #%d", fpath, cur_h + 1);
                                                undo_commit(&app);
                                                app.undo.diff = strndup(cur, slen);
                                                if (app.undo.diff) {
                                                    char umsg[128];
                                                    const char *base = strrchr(fpath, '/');
                                                    snprintf(umsg, sizeof(umsg), "Reverted a change in %.80s", base ? base + 1 : fpath);
                                                    app.undo.diff_len = slen;
                                                    app.undo.hunk = cur_h;
                                                    snprintf(app.undo.path, sizeof(app.undo.path), "%s", abs_p);
                                                    undo_offer(&app, UNDO_HUNK_REVERT, umsg);
                                                }
                                                refresh_workspace_changes(&app);
                                            } else {
                                                snprintf(app.status_msg, sizeof(app.status_msg), "Revert failed: %s", err[0] ? err : "mismatch");
                                            }
                                            ws_hit = true;
                                            break;
                                        }
                                    }
                                    free(pairs);
                                    cur = sec_end;
                                }
                            }
                        }
                        /* Interactive declarative widgets */
                        for (size_t i = 0; i < app.blocks.count; i++) {
                            fly_ui_block_t *blk = &app.blocks.items[i];
                            if (blk->kind != FLY_BLK_WIDGET || blk->collapsed || !blk->viz_data) continue;
                            fly_widget_tree_t *wt = (fly_widget_tree_t *)blk->viz_data;
                            for (size_t wi = 0; wi < wt->flat_count; wi++) {
                                fly_widget_node_t *wn = wt->flat[wi];
                                uint32_t id_base = blk->id * 1000u + wn->uid;
                                if (wn->kind == FLY_W_TOGGLE || wn->kind == FLY_W_CHECKBOX) {
                                    if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("WNode"), id_base))) {
                                        wn->bool_val = !wn->bool_val;
                                    }
                                } else if (wn->kind == FLY_W_SLIDER) {
                                    Clay_ElementId eid = Clay_GetElementIdWithIndex(CLAY_STRING("WNode"), id_base);
                                    if (Clay_PointerOver(eid)) {
                                        Clay_ElementData ed = Clay_GetElementData(eid);
                                        if (ed.found && ed.boundingBox.width > 1.0f) {
                                            wn->track_x = ed.boundingBox.x;
                                            wn->track_w = ed.boundingBox.width;
                                            fly_widget_slider_set_norm(wn, (mx - ed.boundingBox.x) / ed.boundingBox.width);
                                            app.dragging_slider = wn;
                                        }
                                    }
                                } else if (wn->kind == FLY_W_TABS || wn->kind == FLY_W_CHOICE) {
                                    for (size_t oi = 0; oi < wn->option_count; oi++) {
                                        if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("WOpt"), id_base * 16u + (uint32_t)oi))) {
                                            wn->int_val = (int)oi;
                                        }
                                    }
                                } else if (wn->kind == FLY_W_BUTTON) {
                                    if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("WNode"), id_base))) {
                                        fly_buf_t ab;
                                        fly_buf_init(&ab);
                                        if (fly_widget_build_action_json(wt, wn->action[0] ? wn->action : wn->label, &ab) == FLY_OK && ab.data) {
                                            snprintf(wt->last_action_json, sizeof(wt->last_action_json), "%s", ab.data);
                                            snprintf(app.status_msg, sizeof(app.status_msg), "action: %s", wn->action[0] ? wn->action : "submit");
                                            if (wn->submit) {
                                                submit_prompt(&app, ab.data);
                                            } else if (wt->app_name[0]) {
                                                fly_widget_tree_t *slot = wt;
                                                if (dispatch_mini_app_action(&app, &slot, ab.data)) {
                                                    blk->viz_data = slot;
                                                }
                                                fly_buf_free(&ab);
                                                break;
                                            }
                                        }
                                        fly_buf_free(&ab);
                                    }
                                }
                            }
                        }
                        /* Interactive graph zoom/pan + table header sorting */
                        for (size_t i = 0; i < app.blocks.count; i++) {
                            fly_ui_block_t *blk = &app.blocks.items[i];
                            if (blk->kind == FLY_BLK_GRAPH && blk->viz_data) {
                                fly_viz_graph_t *vg = (fly_viz_graph_t *)blk->viz_data;
                                if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("GraphZoom"), blk->id * 4 + 0))) {
                                    vg->zoom = fmaxf(0.45f, vg->zoom - 0.15f);
                                } else if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("GraphZoom"), blk->id * 4 + 1))) {
                                    vg->zoom = fminf(2.2f, vg->zoom + 0.15f);
                                } else if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("GraphZoom"), blk->id * 4 + 2))) {
                                    vg->zoom = 1.0f; vg->pan_x = 0.0f; vg->pan_y = 0.0f;
                                } else {
                                    fly_viz_graph_handle_pointer(vg, mx, my, true, true, false);
                                    if (!app.is_streaming && vg->selected_node >= 0 && (size_t)vg->selected_node < vg->node_count &&
                                        strstr(blk->title, "Session Branches") != nullptr) {
                                        const char *target_sid = vg->nodes[vg->selected_node].id;
                                        if (target_sid[0] && strcmp(target_sid, app.rt->session.id) != 0) {
                                            open_session_in_ui(&app, target_sid);
                                            snprintf(app.status_msg, sizeof(app.status_msg), "Switched to %.12s", target_sid);
                                        }
                                    }
                                }
                            } else if (blk->kind == FLY_BLK_TABLE && blk->viz_data) {
                                fly_viz_table_t *tb = (fly_viz_table_t *)blk->viz_data;
                                for (size_t c = 0; c < tb->col_count; c++) {
                                    if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("TblHdr"), blk->id * 16 + (uint32_t)c))) {
                                        fly_viz_table_sort(tb, (int)c);
                                    }
                                }
                            }
                        }
                        /* 2x2 grid quadrant click (focus / worktree / maximize / +New) */
                        if (app.grid_2x2 && !app.show_favorites) {
                            for (int gs = 0; gs < 4; gs++) {
                                if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("GridStop"), (uint32_t)gs)) && app.qworkers[gs].running) {
                                    (void)stop_pane(&app, gs);
                                    break;
                                }
                                if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("GridQueue"), (uint32_t)gs)) && app.q_queue_len[gs] > 0) {
                                    for (size_t qi = 0; qi < app.q_queue_len[gs]; qi++) free(app.q_prompt_queue[gs][qi]);
                                    app.q_queue_len[gs] = 0;
                                    snprintf(app.status_msg, sizeof(app.status_msg), "Cleared pane %d's queue", gs + 1);
                                    break;
                                }
                                if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("GridWT"), (uint32_t)gs))) {
                                    submit_prompt(&app, app.grid_use_worktrees ? "/worktree off" : "/worktree on");
                                    dirty = true;
                                    break;
                                }
                                if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("GridMax"), (uint32_t)gs))) {
                                    if (!app.is_streaming) {
                                        grid_select_slot(&app, gs);
                                        app.grid_2x2 = false;
                                        snprintf(app.status_msg, sizeof(app.status_msg), "Maximized pane %d", gs + 1);
                                    }
                                    dirty = true;
                                    break;
                                }
                                if (!app.grid_sids[gs][0] && Clay_PointerOver(CLAY_IDI("GridOpen", (uint32_t)gs))) {
                                    if (!app.is_streaming) {
                                        grid_select_slot(&app, gs);
                                        palette_open(&app, "session: ");
                                    }
                                    dirty = true;
                                    break;
                                }
                                if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("GridNew"), (uint32_t)gs))) {
                                    if (!app.is_streaming && fly_runtime_new_session(app.rt, nullptr, nullptr) == FLY_OK) {
                                        app.grid_active = gs;
                                        snprintf(app.grid_sids[gs], sizeof(app.grid_sids[0]), "%s", app.rt->session.id);
                                        clear_blocks_with_textures(&app);
                                        update_window_title(&app);
                                        refresh_sessions(&app);
                                    }
                                    dirty = true;
                                    break;
                                }
                                if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("GridPane"), (uint32_t)gs))) {
                                    if (!app.is_streaming) grid_select_slot(&app, gs);
                                    dirty = true;
                                    break;
                                }
                            }
                        }
                        /* Collapsible block headers, Copy, Pin, Diff Split/Hunks, ShowAll, SendAction & Select */
                        bool block_ui_hit = false;
                        for (size_t i = 0; i < app.blocks.count; i++) {
                            fly_ui_block_t *blk = &app.blocks.items[i];
                            if (blk->text && blk->len > 0 &&
                                Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("FavBtn"), blk->id))) {
                                toggle_block_favorite(&app, blk);
                                block_ui_hit = true;
                                continue;
                            }
                            if (blk->output_id[0] && !blk->is_running && !blk->collapsed && !blk->folded && Clay_PointerOver(CLAY_IDI("FullOutBtn", blk->id))) {
                                toggle_full_output(&app, blk);
                                block_ui_hit = true;
                                continue;
                            }
                            if (blk->kind == FLY_BLK_SVG && blk->text && blk->len > 0 &&
                                Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("SvgRawBtn"), blk->id))) {
                                blk->show_raw = !blk->show_raw;
                                block_ui_hit = true;
                                continue;
                            }
                            if (blk->text && blk->len > 0 &&
                                Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("CopyBtn"), blk->id))) {
                                SDL_SetClipboardText(blk->text);
                                copy_flash_start(&app, COPY_FLASH_BLOCK, blk->id, 0, 0);
                                snprintf(app.status_msg, sizeof(app.status_msg), (blk->kind == FLY_BLK_SVG) ? "Copied raw SVG!" : "Copied!");
                                block_ui_hit = true;
                                continue;
                            }
                            if (blk->kind == FLY_BLK_CODE && !blk->show_all_lines &&
                                Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("ShowAllBtn"), blk->id))) {
                                blk->show_all_lines = true;
                                block_ui_hit = true;
                                continue;
                            }
                            if (blk->kind == FLY_BLK_WIDGET && blk->viz_data) {
                                fly_widget_tree_t *wt = (fly_widget_tree_t *)blk->viz_data;
                                if (wt->last_action_json[0] &&
                                    Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("SendActionBtn"), blk->id))) {
                                    submit_prompt(&app, wt->last_action_json);
                                    block_ui_hit = true;
                                    continue;
                                }
                            }
                            if (blk->kind == FLY_BLK_TABLE && blk->viz_data &&
                                Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("TableToChartBtn"), blk->id))) {
                                fly_viz_chart_t *nc = fly_viz_chart_from_table((const fly_viz_table_t *)blk->viz_data, FLY_CHART_BAR);
                                if (nc) {
                                    fly_blocks_push_viz(&app.blocks, FLY_BLK_CHART, nc->title, nc, fly_viz_chart_free);
                                    app.auto_scroll = true;
                                    snprintf(app.status_msg, sizeof(app.status_msg), "Chart created from table");
                                } else {
                                    snprintf(app.status_msg, sizeof(app.status_msg), "No numeric columns");
                                }
                                block_ui_hit = true;
                                continue;
                            }
                            if (blk->group_n > 0 && Clay_PointerOver(CLAY_IDI("GroupHdr", blk->id))) {
                                tool_group_toggle(&app, i);
                                block_ui_hit = true;
                                continue;
                            }
                            if (blk->kind == FLY_BLK_CHART && blk->viz_data &&
                                Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("ChartToggleBtn"), blk->id))) {
                                fly_viz_chart_t *vc = (fly_viz_chart_t *)blk->viz_data;
                                if (vc->kind == FLY_CHART_BAR) vc->kind = FLY_CHART_LINE;
                                else if (vc->kind == FLY_CHART_LINE) vc->kind = FLY_CHART_BAR;
                                block_ui_hit = true;
                                continue;
                            }
                            if (blk->kind == FLY_BLK_DIFF) {
                                if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("DiffSplitBtn"), blk->id))) {
                                    blk->diff_split = !blk->diff_split;
                                    block_ui_hit = true;
                                    continue;
                                }
                                bool hunk_hit = false;
                                for (uint32_t hi = 0; hi < 32; hi++) {
                                    bool is_acc = Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("HunkAcc"), blk->id * 64u + hi));
                                    bool is_rej = !is_acc && Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("HunkRej"), blk->id * 64u + hi));
                                    if (!is_acc && !is_rej) continue;
                                    hunk_hit = true;
                                    block_ui_hit = true;
                                    char target_path[512] = { 0 };
                                    if (blk->file_path[0]) snprintf(target_path, sizeof(target_path), "%s", blk->file_path);
                                    else if (blk->text) (void)fly_diff_extract_path(blk->text, blk->len, target_path, sizeof(target_path));
                                    struct stat dst;
                                    bool has_file = target_path[0] && (stat(target_path, &dst) == 0);
                                    if (has_file && blk->text) {
                                        int8_t desired = is_acc ? 1 : -1;
                                        if (blk->hunk_state[hi] != desired) {
                                            char herr[160] = { 0 };
                                            if (fly_diff_apply_hunk(target_path, blk->text, blk->len, (int)hi, is_rej, herr, sizeof(herr))) {
                                                blk->hunk_state[hi] = desired;
                                                snprintf(app.status_msg, sizeof(app.status_msg), "%s hunk %u: %s",
                                                         is_acc ? "Applied" : "Reverted", hi + 1, target_path);
                                            } else {
                                                snprintf(app.status_msg, sizeof(app.status_msg), "%s", herr[0] ? herr : "Patch failed");
                                            }
                                        } else {
                                            snprintf(app.status_msg, sizeof(app.status_msg), "Hunk %u already %s",
                                                     hi + 1, is_acc ? "applied" : "reverted");
                                        }
                                    } else {
                                        blk->hunk_state[hi] = is_acc ? 1 : -1;
                                        snprintf(app.status_msg, sizeof(app.status_msg), "Hunk %u %s (preview)",
                                                 hi + 1, is_acc ? "accepted" : "rejected");
                                    }
                                    break;
                                }
                                if (hunk_hit) continue;
                            }
                            if (blk->text && blk->len > 0 &&
                                Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("BlockMoreBtn"), blk->id))) {
                                app.show_ctx_menu = true;
                                app.ctx_block_id = blk->id;
                                app.ctx_x = mx;
                                app.ctx_y = my;
                                block_ui_hit = true;
                                continue;
                            }
                            if (blk->kind == FLY_BLK_USER && blk->text && blk->len > 0) {
                                if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("EditUserBtn"), blk->id))) {
                                    if (blk->len >= sizeof(app.edit_fork_text)) {
                                        snprintf(app.status_msg, sizeof(app.status_msg), "This prompt is too long to edit here");
                                        block_ui_hit = true;
                                        continue;
                                    }
                                    bool had_draft = app.input_len > 0;
                                    composer_replace(&app, blk->text);
                                    snprintf(app.edit_fork_text, sizeof(app.edit_fork_text), "%s", blk->text);
                                    snprintf(app.status_msg, sizeof(app.status_msg), "%s",
                                             had_draft ? "Editing an earlier prompt. Your draft is kept: press Up" : "Editing an earlier prompt");
                                    block_ui_hit = true;
                                    continue;
                                }
                                if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("RegenUserBtn"), blk->id))) {
                                    if (!app.is_streaming) {
                                        char *dup = strdup(blk->text);
                                        if (dup) {
                                            if (fly_runtime_fork_before_text(app.rt, dup) == FLY_OK) {
                                                load_session_blocks(&app, app.rt->session.id);
                                                refresh_sessions(&app);
                                            }
                                            submit_prompt(&app, dup);
                                            free(dup);
                                        }
                                    } else {
                                        (void)prompt_queue_push(&app, blk->text);
                                        snprintf(app.status_msg, sizeof(app.status_msg), "Queued regen (%zu)", app.prompt_queue_len);
                                    }
                                    block_ui_hit = true;
                                    continue;
                                }
                                if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("XrayUserBtn"), blk->id))) {
                                    app.show_drawer = true;
                                    app.drawer_mode = 7;
                                    if (app.drawer_w < 480.0f) app.drawer_w = 480.0f;
                                    if (!app.xray_sections) app.xray_sections = 0x01u;
                                    app.xray_turn_idx = 0;
                                    app.xray_open_span = -1;
                                    app.last_xray_seq = fly_trace_seq();
                                    block_ui_hit = true;
                                    continue;
                                }
                                if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("RewindUserBtn"), blk->id))) {
                                    if (!app.is_streaming) {
                                        char e_id[64] = "", ck_cwd[1024] = "", tree_sha[64] = "";
                                        if (app.rt->store &&
                                            fly_store_checkpoint_find_by_text(app.rt->store, app.rt->session.id, blk->text,
                                                                              e_id, ck_cwd, sizeof(ck_cwd), tree_sha) == FLY_OK) {
                                            char rerr[256] = "";
                                            if (rewind_files(&app, ck_cwd, tree_sha, rerr, sizeof(rerr))) {
                                                char *dup = strdup(blk->text);
                                                if (dup) {
                                                    if (fly_runtime_fork_before_text(app.rt, dup) == FLY_OK) {
                                                        load_session_blocks(&app, app.rt->session.id);
                                                        refresh_sessions(&app);
                                                    }
                                                    composer_replace(&app, dup);
                                                    free(dup);
                                                }
                                                snprintf(app.status_msg, sizeof(app.status_msg), "Rewound files + branch to %.10s", tree_sha);
                                            } else {
                                                snprintf(app.status_msg, sizeof(app.status_msg), "Rewind failed: %.120s", rerr);
                                            }
                                        } else {
                                            snprintf(app.status_msg, sizeof(app.status_msg), "No checkpoint saved for this turn");
                                        }
                                    } else {
                                        snprintf(app.status_msg, sizeof(app.status_msg), "Stop streaming before rewinding");
                                    }
                                    block_ui_hit = true;
                                    continue;
                                }
                            }
                            if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("BlockCard"), blk->id))) {
                                app.selected_block_id = blk->id;
                            }
                            if (blk->kind == FLY_BLK_THINKING || blk->kind == FLY_BLK_TOOL ||
                                blk->kind == FLY_BLK_DIFF || blk->kind == FLY_BLK_CHART ||
                                blk->kind == FLY_BLK_GRAPH || blk->kind == FLY_BLK_TABLE ||
                                blk->kind == FLY_BLK_WIDGET || blk->kind == FLY_BLK_SVG ||
                                blk->kind == FLY_BLK_IMAGE) {
                                if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("BlockHdr"), blk->id))) {
                                    blk->collapsed = !blk->collapsed;
                                    block_ui_hit = true;
                                }
                            }
                        }
                        /* Start character-range text selection if pointer hits a rendered line in Stream. */
                        app.sel_active = false;
                        app.sel_dragging = false;
                        Clay_ElementData sed = Clay_GetElementData(CLAY_ID("Stream"));
                        if (!block_ui_hit && sed.found && mx >= sed.boundingBox.x && mx <= sed.boundingBox.x + sed.boundingBox.width &&
                            my >= sed.boundingBox.y && my <= sed.boundingBox.y + sed.boundingBox.height) {
                            for (size_t i = 0; i < app.sel_line_count; i++) {
                                const sel_line_rec_t *r = &app.sel_lines[i];
                                if (r->h <= 0.0f) continue;
                                if (my >= r->y && my <= r->y + r->h && mx >= r->x - 6.0f) {
                                    const fly_ui_block_t *sb = fly_blocks_find(&app.blocks, r->block_id);
                                    if (sb && sb->text) {
                                        size_t lln = r->line_end - r->line_start;
                                        size_t rel = 0;
                                        if (lln > 0) {
                                            const fly_shaped_line_t *sl = fly_text_shape(&app.te, sb->text + r->line_start, lln, r->font_id, r->font_size);
                                            rel = fly_text_hit_test(sl, sb->text + r->line_start, lln, mx - r->x);
                                        }
                                        app.sel_active = true;
                                        app.sel_dragging = true;
                                        app.sel_block_id = r->block_id;
                                        app.sel_start_byte = r->line_start + rel;
                                        app.sel_end_byte = app.sel_start_byte;
                                        app.selected_block_id = r->block_id;
                                    }
                                    break;
                                }
                            }
                        }
                    }
                    dirty = true;
                    break;
                case SDL_EVENT_MOUSE_BUTTON_UP:
                    if (fabsf(ev.button.x - app.mouse_down_x) < 4.0f && fabsf(ev.button.y - app.mouse_down_y) < 4.0f &&
                        !app.show_export && !app.show_palette) {
                        bool opened_link = false;
                        for (size_t li = 0; li < app.link_hit_count; li++) {
                            if (Clay_PointerOver(Clay_GetElementIdWithIndex(CLAY_STRING("LinkHit"), (uint32_t)li))) {
                                if (fly_link_open(app.link_hits[li].target, app.link_hits[li].is_url)) {
                                    snprintf(app.status_msg, sizeof(app.status_msg), "Opened %s",
                                             app.link_hits[li].is_url ? "URL" : "path");
                                } else {
                                    snprintf(app.status_msg, sizeof(app.status_msg), "Open failed");
                                }
                                opened_link = true;
                                break;
                            }
                        }
                        if (!opened_link && !app.show_favorites) {
                            Clay_ElementData sed = Clay_GetElementData(CLAY_ID("Stream"));
                            if (sed.found && mx >= sed.boundingBox.x && mx <= sed.boundingBox.x + sed.boundingBox.width &&
                                my >= sed.boundingBox.y && my <= sed.boundingBox.y + sed.boundingBox.height) {
                                for (size_t i = 0; i < app.sel_line_count; i++) {
                                    const sel_line_rec_t *r = &app.sel_lines[i];
                                    if (r->h <= 0.0f || my < r->y || my > r->y + r->h || mx < r->x) continue;
                                    const fly_ui_block_t *blk = fly_blocks_find(&app.blocks, r->block_id);
                                    if (!blk || !blk->text || r->line_end <= r->line_start) continue;
                                    size_t lln = r->line_end - r->line_start;
                                    fly_link_span_t links[16];
                                    size_t ln = fly_links_find(blk->text + r->line_start, lln, app.launch_cwd, links, 16);
                                    if (ln == 0) continue;
                                    const fly_shaped_line_t *sl = fly_text_shape(&app.te, blk->text + r->line_start, lln, r->font_id, r->font_size);
                                    size_t hb = fly_text_hit_test(sl, blk->text + r->line_start, lln, mx - r->x);
                                    for (size_t k = 0; k < ln; k++) {
                                        if (hb >= links[k].start && hb <= links[k].end) {
                                            if (fly_link_open(links[k].target, links[k].is_url)) {
                                                snprintf(app.status_msg, sizeof(app.status_msg), "Opened %s",
                                                         links[k].is_url ? "URL" : "path");
                                            }
                                            opened_link = true;
                                            break;
                                        }
                                    }
                                    if (opened_link) break;
                                }
                            }
                        }
                    }
                    mouse_down = false;
                    app.dragging_slider = nullptr;
                    app.drag_scroll_idx = -1;
                    if (app.drag_split_idx >= 0) pane_sizes_save(&app);
                    app.drag_split_idx = -1;
                    app.sel_dragging = false;
                    for (size_t i = 0; i < app.blocks.count; i++) {
                        if (app.blocks.items[i].kind == FLY_BLK_GRAPH && app.blocks.items[i].viz_data) {
                            fly_viz_graph_handle_pointer((fly_viz_graph_t *)app.blocks.items[i].viz_data, mx, my, false, false, true);
                        }
                    }
                    dirty = true;
                    break;
                case SDL_EVENT_TEXT_INPUT: {
                    if (app.show_confirm) break;
                    caret_reset(&app);
                    normalize_focus(&app);
                    app.file_pop_dismissed = false;
                    edit_field_t tf = active_edit_field(&app);
                    (void)delete_active_input_sel(&app, &tf, false);
                    insert_utf8_at_caret(tf.buf, tf.len, tf.caret, tf.cap, ev.text.text);
                    on_field_mutated(&app);
                    app.ime_preedit[0] = '\0';
                    dirty = true;
                    break;
                }
                case SDL_EVENT_TEXT_EDITING:
                    snprintf(app.ime_preedit, sizeof(app.ime_preedit), "%s", ev.edit.text ? ev.edit.text : "");
                    dirty = true;
                    break;
                case SDL_EVENT_KEY_DOWN: {
                    SDL_Keycode key = ev.key.key;
                    SDL_Keymod mod = ev.key.mod;
                    bool cmd   = (mod & SDL_KMOD_GUI) != 0;
                    bool ctrl  = (mod & SDL_KMOD_CTRL) != 0;
                    bool shift = (mod & SDL_KMOD_SHIFT) != 0;
                    caret_reset(&app);
                    normalize_focus(&app);

                    if (app.show_confirm) {
                        if (key == SDLK_ESCAPE) app.show_confirm = false;
                        else if ((key == SDLK_RETURN || key == SDLK_KP_ENTER) && !ev.key.repeat &&
                                 (app.confirm_kind != CONFIRM_SEND_SECRET || cmd || ctrl)) confirm_run(&app);
                        dirty = true;
                        break;
                    }
                    if (app.show_approval) {
                        int verdict = approval_key(key, mod, ev.key.repeat);
                        if (verdict != 0) {
                            resolve_tool_approval(&app, verdict > 0 ? FLY_APPROVE_ONCE : FLY_APPROVE_NO);
                            dirty = true;
                            break;
                        }
                    }

                    if (terminal_key(&app, key, mod)) {
                        dirty = true;
                        break;
                    }

                    /* Cmd+Shift+R triggers async rebuild + self-test + state-preserving hot restart. */
                    if (cmd && !ctrl && shift && key == SDLK_R) {
                        start_hot_reload(&app);
                        dirty = true;
                        break;
                    }
                    /* Cmd+B toggles the outline; Cmd+Option+B toggles right drawer; Cmd+Option+Shift+B maximizes right drawer. */
                    if (cmd && !ctrl && key == SDLK_B) {
                        bool alt = (mod & SDL_KMOD_ALT) != 0;
                        if (alt && shift) {
                            if (!app.show_drawer) {
                                app.show_drawer = true;
                                app.drawer_max = true;
                            } else {
                                app.drawer_max = !app.drawer_max;
                            }
                            snprintf(app.status_msg, sizeof(app.status_msg),
                                     app.drawer_max ? "Drawer maximized (Cmd+Option+Shift+B to restore)" : "Drawer restored");
                        } else if (alt) {
                            app.show_drawer = !app.show_drawer;
                            if (!app.show_drawer) app.drawer_max = false;
                            snprintf(app.status_msg, sizeof(app.status_msg),
                                     app.show_drawer ? "Drawer shown" : "Drawer hidden");
                        } else if (!shift) {
                            app.show_sidebar = !app.show_sidebar;
                        }
                        dirty = true;
                        break;
                    }
                    /* Cmd+K toggles Command Palette (Ctrl+K stays kill-to-end-of-line). */
                    if (cmd && !ctrl && key == SDLK_K) {
                        if (app.show_palette) {
                            app.show_palette = false;
                            app.focus = FOCUS_COMPOSER;
                            input_sel_clear(&app);
                        } else {
                            palette_open(&app, "");
                        }
                        dirty = true;
                        break;
                    }
                    /* Cmd+Shift+Enter toggles maximize/restore of the active 2x2 pane (preserves all 4 sessions). */
                    if (cmd && !ctrl && shift && (key == SDLK_RETURN || key == SDLK_KP_ENTER)) {
                        if (app.grid_2x2) {
                            app.grid_2x2 = false;
                            snprintf(app.status_msg, sizeof(app.status_msg), "Maximized pane %d (Cmd+Shift+Enter to restore 2x2)", app.grid_active + 1);
                        } else {
                            app.grid_2x2 = true;
                            if (!app.grid_sids[0][0] && app.rt && app.rt->session.id[0]) {
                                snprintf(app.grid_sids[0], sizeof(app.grid_sids[0]), "%s", app.rt->session.id);
                            }
                            snprintf(app.status_msg, sizeof(app.status_msg), "Restored 2x2 grid");
                        }
                        dirty = true;
                        break;
                    }
                    /* Cmd+1..4 switches straight to 2x2 pane 1..4 (turns on 2x2 if off). */
                    if (cmd && !ctrl && !shift && key >= SDLK_1 && key <= SDLK_4) {
                        int target = (int)(key - SDLK_1);
                        if (!app.grid_2x2) grid_toggle(&app);
                        if (!app.is_streaming) {
                            grid_select_slot(&app, target);
                            snprintf(app.status_msg, sizeof(app.status_msg), "Pane %d active", target + 1);
                        }
                        dirty = true;
                        break;
                    }
                    /* Cmd+Shift+F opens Find-in-Session bar; Cmd+F searches all sessions. */
                    if (cmd && !ctrl && shift && key == SDLK_F) {
                        app.find.open = true;
                        app.focus = FOCUS_FIND;
                        gui_find_scan(&app.find, &app.blocks);
                        input_sel_clear(&app);
                        dirty = true;
                        break;
                    }
                    /* Cmd+F searches all sessions, by name and by text. */
                    if (cmd && !ctrl && !shift && key == SDLK_F) {
                        palette_open(&app, "session: ");
                        dirty = true;
                        break;
                    }
                    /* Cmd+N starts a new SQLite session (Ctrl+N stays next line / history). */
                    if (cmd && !ctrl && !shift && key == SDLK_N) {
                        if (app.remote_conn != nullptr) {
                            start_remote_op(&app, 5, nullptr, nullptr, false);
                            dirty = true;
                            break;
                        }
                        bg_detach_current(&app);
                        if (fly_runtime_new_session(app.rt, nullptr, nullptr) == FLY_OK) {
                            app.show_palette = false;
                            app.show_export = false;
                            app.show_favorites = false;
                            app.slash_dismissed = true;
                            app.focus = FOCUS_COMPOSER;
                            app.edit_fork_text[0] = '\0'; /* the draft itself moves to the new session */
                            input_sel_clear(&app);
                            clear_blocks_with_textures(&app);
                            if (app.grid_2x2 && app.grid_active >= 0 && app.grid_active < 4) {
                                snprintf(app.grid_sids[app.grid_active], sizeof(app.grid_sids[0]), "%s", app.rt->session.id);
                            }
                            app.stream_scroll_y = 0.0f;
                            app.auto_scroll = true;
                            update_window_title(&app);
                            refresh_sessions(&app);
                            snprintf(app.status_msg, sizeof(app.status_msg), "New session %.12s", app.rt->session.id);
                        }
                        dirty = true;
                        break;
                    }
                    if (app.show_rename) {
                        if (key == SDLK_ESCAPE) {
                            app.show_rename = false;
                            app.focus = FOCUS_COMPOSER;
                            input_sel_clear(&app);
                        } else if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
                            save_rename_modal(&app);
                        } else {
                            (void)handle_edit_key(&app, key, mod);
                        }
                        dirty = true;
                        break;
                    }
                    if (key == SDLK_ESCAPE && app.focus == FOCUS_GIT_COMMIT) {
                        app.focus = FOCUS_COMPOSER;
                        input_sel_clear(&app);
                        dirty = true;
                        break;
                    }
                    if (key == SDLK_ESCAPE && app.edit_fork_text[0] != '\0' && !app.show_palette && !app.show_models && !app.show_export) {
                        app.edit_fork_text[0] = '\0';
                        snprintf(app.status_msg, sizeof(app.status_msg), "Branch-edit cancelled");
                        dirty = true;
                        break;
                    }
                    if (app.show_more && key == SDLK_ESCAPE) {
                        app.show_more = false;
                        dirty = true;
                        break;
                    }
                    if (app.show_ctx_menu && key == SDLK_ESCAPE) {
                        app.show_ctx_menu = false;
                        dirty = true;
                        break;
                    }
                    if (app.show_export) {
                        if (key == SDLK_ESCAPE) {
                            app.show_export = false;
                            app.focus = FOCUS_COMPOSER;
                            input_sel_clear(&app);
                        } else if (key == SDLK_TAB) {
                            app.focus = (app.focus == FOCUS_EXP_DIR) ? FOCUS_EXP_NAME : FOCUS_EXP_DIR;
                            input_sel_clear(&app);
                        } else if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
                            save_export_modal(&app);
                        } else {
                            (void)handle_edit_key(&app, key, mod);
                        }
                        dirty = true;
                        break;
                    }
                    if (app.find.open && app.focus == FOCUS_FIND) {
                        if (key == SDLK_ESCAPE) {
                            app.find.open = false;
                            app.focus = FOCUS_COMPOSER;
                            input_sel_clear(&app);
                        } else if (key == SDLK_RETURN || key == SDLK_KP_ENTER || key == SDLK_DOWN) {
                            uint32_t bid = gui_find_step(&app.find, shift ? -1 : 1);
                            if (bid > 0) app.scroll_to_block_id = bid;
                        } else if (key == SDLK_UP) {
                            uint32_t bid = gui_find_step(&app.find, -1);
                            if (bid > 0) app.scroll_to_block_id = bid;
                        } else {
                            (void)handle_edit_key(&app, key, mod);
                        }
                        dirty = true;
                        break;
                    }
                    if (app.show_models) {
                        model_pick_item_t mitems[48];
                        int mcount = collect_model_pick_items(&app, mitems, 48);
                        int mlim = mcount < 12 ? mcount : 12;
                        if (key == SDLK_ESCAPE) {
                            app.show_models = false;
                            app.focus = FOCUS_COMPOSER;
                            input_sel_clear(&app);
                        } else if ((key == SDLK_DOWN || (ctrl && !cmd && key == SDLK_N)) && mlim > 0) {
                            app.models_sel = (app.models_sel + 1) % mlim;
                        } else if ((key == SDLK_UP || (ctrl && !cmd && key == SDLK_P)) && mlim > 0) {
                            app.models_sel = (app.models_sel - 1 + mlim) % mlim;
                        } else if ((key == SDLK_RETURN || key == SDLK_KP_ENTER) && mlim > 0) {
                            input_sel_clear(&app);
                            apply_model_pick_item(&app, &mitems[app.models_sel]);
                        } else {
                            (void)handle_edit_key(&app, key, mod);
                        }
                        dirty = true;
                        break;
                    }
                    if (focus_is_settings(&app) && !app.show_palette) {
                        if (app.cfg_pick_target != 0 && (key == SDLK_DOWN || key == SDLK_UP || key == SDLK_RETURN || key == SDLK_KP_ENTER || key == SDLK_ESCAPE)) {
                            char mopt[8][256];
                            const char *q = (app.cfg_pick_target == 1) ? app.cfg_model : app.cfg_aux;
                            int mc = collect_cfg_model_matches(&app, q, mopt, 8);
                            if (key == SDLK_ESCAPE) {
                                app.cfg_pick_target = 0;
                                dirty = true;
                                break;
                            } else if (mc > 0 && key == SDLK_DOWN) {
                                app.cfg_pick_sel = (app.cfg_pick_sel + 1) % mc;
                                dirty = true;
                                break;
                            } else if (mc > 0 && key == SDLK_UP) {
                                app.cfg_pick_sel = (app.cfg_pick_sel - 1 + mc) % mc;
                                dirty = true;
                                break;
                            } else if (mc > 0 && (key == SDLK_RETURN || key == SDLK_KP_ENTER)) {
                                int idx = (app.cfg_pick_sel >= 0 && app.cfg_pick_sel < mc) ? app.cfg_pick_sel : 0;
                                if (app.cfg_pick_target == 1) {
                                    snprintf(app.cfg_model, sizeof(app.cfg_model), "%s", mopt[idx]);
                                    app.cfg_model_len = strlen(app.cfg_model); app.cfg_model_caret = app.cfg_model_len;
                                } else {
                                    snprintf(app.cfg_aux, sizeof(app.cfg_aux), "%s", mopt[idx]);
                                    app.cfg_aux_len = strlen(app.cfg_aux); app.cfg_aux_caret = app.cfg_aux_len;
                                }
                                app.cfg_pick_target = 0;
                                app.cfg_pick_sel = 0;
                                dirty = true;
                                break;
                            }
                        }
                        if (key == SDLK_ESCAPE) {
                            if (app.drawer_mode == 3) app.show_drawer = false;
                            app.focus = FOCUS_COMPOSER;
                            input_sel_clear(&app);
                        } else if (key == SDLK_TAB) {
                            if (app.cfg_tab == 4) {
                                static const focus_target_t k_rorder[4] = {
                                    FOCUS_CFG_REM_NAME, FOCUS_CFG_REM_HOST, FOCUS_CFG_REM_PORT, FOCUS_CFG_REM_BIN,
                                };
                                for (int i = 0; i < 4; i++) {
                                    if (app.focus != k_rorder[i]) continue;
                                    app.focus = k_rorder[(i + (shift ? 3 : 1)) % 4];
                                    break;
                                }
                            } else {
                                /* Same order as on screen; the MCP tab has a single field. */
                                static const focus_target_t k_order[5] = {
                                    FOCUS_CFG_NAME, FOCUS_CFG_URL, FOCUS_CFG_KEY, FOCUS_CFG_MODEL, FOCUS_CFG_AUX,
                                };
                                for (int i = 0; i < 5; i++) {
                                    if (app.focus != k_order[i]) continue;
                                    app.focus = k_order[(i + (shift ? 4 : 1)) % 5];
                                    break;
                                }
                            }
                            app.cfg_pick_target = 0;
                            input_sel_clear(&app);
                        } else if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
                            input_sel_clear(&app);
                            if (app.focus == FOCUS_CFG_MCP) add_mcp_server(&app);
                            else if (app.focus >= FOCUS_CFG_REM_NAME && app.focus <= FOCUS_CFG_REM_BIN) add_remote_server(&app);
                            else save_config_modal(&app);
                        } else {
                            (void)handle_edit_key(&app, key, mod);
                        }
                        dirty = true;
                        break;
                    }
                    if (app.show_palette) {
                        palette_item_t pitems[FLY_PALETTE_MAX];
                        int pcount = collect_palette_items(&app, pitems, FLY_PALETTE_MAX);
                        if (key == SDLK_ESCAPE && app.show_sess_ctx) {
                            app.show_sess_ctx = false;
                        } else if (key == SDLK_ESCAPE) {
                            app.show_palette = false;
                            app.focus = FOCUS_COMPOSER;
                            input_sel_clear(&app);
                        } else if ((key == SDLK_DOWN || (ctrl && !cmd && key == SDLK_N)) && pcount > 0) {
                            palette_move(&app, 1);
                        } else if ((key == SDLK_UP || (ctrl && !cmd && key == SDLK_P)) && pcount > 0) {
                            palette_move(&app, -1);
                        } else if ((key == SDLK_RETURN || key == SDLK_KP_ENTER) && pcount > 0) {
                            input_sel_clear(&app);
                            if (app.palette_sel >= pcount) app.palette_sel = pcount - 1;
                            char pcmd[128];
                            snprintf(pcmd, sizeof(pcmd), "%s", pitems[app.palette_sel].cmd);
                            exec_palette_cmd(&app, pcmd);
                        } else {
                            (void)handle_edit_key(&app, key, mod);
                        }
                        dirty = true;
                        break;
                    }

                    /* @file popup navigation (Up/Down/Tab/Enter/Esc) */
                    if (file_menu_active(&app)) {
                        char fq[128] = { 0 };
                        (void)find_at_mention_start(app.input_buf, app.input_caret, fq, sizeof(fq));
                        char fitems[12][128];
                        int fcount = collect_at_files(&app, fq, fitems, 12);
                        if (fcount > 0) {
                            if (app.file_pop_sel >= fcount) app.file_pop_sel = fcount - 1;
                            if (app.file_pop_sel < 0) app.file_pop_sel = 0;
                            if (key == SDLK_ESCAPE) { app.file_pop_dismissed = true; dirty = true; break; }
                            else if (key == SDLK_DOWN) { app.file_pop_sel = (app.file_pop_sel + 1) % fcount; dirty = true; break; }
                            else if (key == SDLK_UP) { app.file_pop_sel = (app.file_pop_sel - 1 + fcount) % fcount; dirty = true; break; }
                            else if (key == SDLK_TAB || key == SDLK_RETURN || key == SDLK_KP_ENTER) {
                                apply_at_file(&app, fitems[app.file_pop_sel]);
                                dirty = true;
                                break;
                            }
                        }
                    }
                    /* Slash command popup navigation (Up/Down/Tab/Enter/Esc) */
                    if (slash_menu_active(&app)) {
                        slash_item_t sitems[FLY_SLASH_MAX];
                        int scount = collect_slash_items(app.rt, app.input_buf, sitems, FLY_SLASH_MAX);
                        if (scount > 0) {
                            if (app.slash_sel >= scount) app.slash_sel = scount - 1;
                            if (app.slash_sel < 0) app.slash_sel = 0;
                            if (key == SDLK_ESCAPE) {
                                app.slash_dismissed = true;
                                dirty = true;
                                break;
                            } else if (key == SDLK_DOWN || (ctrl && !cmd && key == SDLK_N)) {
                                app.slash_sel = (app.slash_sel + 1) % scount;
                                dirty = true;
                                break;
                            } else if (key == SDLK_UP || (ctrl && !cmd && key == SDLK_P)) {
                                app.slash_sel = (app.slash_sel - 1 + scount) % scount;
                                dirty = true;
                                break;
                            } else if (key == SDLK_TAB) {
                                apply_slash_item(&app, &sitems[app.slash_sel], false);
                                dirty = true;
                                break;
                            } else if ((key == SDLK_RETURN || key == SDLK_KP_ENTER) && !shift) {
                                const slash_item_t *it = &sitems[app.slash_sel];
                                bool has_custom_args = (strchr(app.input_buf, ' ') != nullptr) &&
                                                       (it->needs_args || strncmp(app.input_buf, it->cmd, strlen(it->cmd)) == 0);
                                if (has_custom_args) {
                                    input_sel_clear(&app);
                                    app.slash_dismissed = false;
                                    composer_submit(&app);
                                } else {
                                    apply_slash_item(&app, it, true);
                                }
                                dirty = true;
                                break;
                            }
                        }
                    }

                    if (key == SDLK_ESCAPE) {
                        if (app.input_sel_active) {
                            input_sel_clear(&app);
                        } else if (stop_active(&app)) {
                            /* stopped the agent in view */
                        } else if (app.show_drawer) {
                            app.show_drawer = false;
                            app.drawer_max = false;
                        } else if (app.show_favorites) {
                            app.show_favorites = false;
                        } else if (app.selected_block_id != 0) {
                            app.selected_block_id = 0;
                        }
                    } else if (ghost_key(&app, key, mod) || (key == SDLK_TAB && !shift && placeholder_next(&app)) || handle_edit_key(&app, key, mod)) {
                        /* handled */
                    } else if ((key == SDLK_UP || (ctrl && !cmd && key == SDLK_P)) && app.focus == FOCUS_COMPOSER) {
                        edit_field_t cf = active_edit_field(&app);
                        if (!move_caret_vertical(&app, &cf, -1) && app.history.count > 0) {
                            input_sel_clear(&app);
                            history_step(&app, -1);
                        } else if (!shift) {
                            input_sel_clear(&app);
                        }
                    } else if ((key == SDLK_DOWN || (ctrl && !cmd && key == SDLK_N)) && app.focus == FOCUS_COMPOSER) {
                        edit_field_t cf = active_edit_field(&app);
                        if (!move_caret_vertical(&app, &cf, 1) && app.history.count > 0) {
                            input_sel_clear(&app);
                            history_step(&app, 1);
                        } else if (!shift) {
                            input_sel_clear(&app);
                        }
                    } else if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
                        if (app.focus == FOCUS_GIT_COMMIT) {
                            char err[256] = "";
                            if (fly_git_commit(app.rt->cwd, app.git_commit_buf, err, sizeof(err))) {
                                tour_mark(&app, FLY_TOUR_COMMIT);
                                app.git_commit_buf[0] = '\0'; app.git_commit_len = 0; app.git_commit_caret = 0;
                                app.focus = FOCUS_COMPOSER;
                                snprintf(app.status_msg, sizeof(app.status_msg), "Committed changes");
                                refresh_workspace_changes(&app);
                            } else {
                                snprintf(app.status_msg, sizeof(app.status_msg), "Commit failed: %s", err);
                            }
                        } else if (shift) {
                            edit_field_t cf = active_edit_field(&app);
                            (void)delete_active_input_sel(&app, &cf, false);
                            insert_utf8_at_caret(app.input_buf, &app.input_len, &app.input_caret, sizeof(app.input_buf), "\n");
                        } else {
                            input_sel_clear(&app);
                            composer_submit(&app);
                        }
                    }
                    dirty = true;
                    break;
                }
                default:
                    break;
            }
        } while (SDL_PollEvent(&ev));
    }

    /* Deny every request, including ones the UI never got to show, or the joins below would hang. */
    if (app.approval_sync_init) {
        approval_hide(&app);
        pthread_mutex_lock(&app.approval_mu);
        app.approval_closing = true;
        pthread_cond_broadcast(&app.approval_cv);
        pthread_mutex_unlock(&app.approval_mu);
    }
    undo_commit(&app);
    if (app.worker_active) {
        fly_agent_abort(&app.rt->agent);
        pthread_join(app.worker, nullptr);
        app.worker_active = false;
    }
    for (int i = 0; i < FLY_BG_MAX; i++) {
        if (app.bg[i].mu_init) {
            pthread_mutex_lock(&app.bg[i].mu);
            app.bg[i].abort_req = true;
            if (app.bg[i].live_rt) fly_agent_abort(&app.bg[i].live_rt->agent);
            pthread_mutex_unlock(&app.bg[i].mu);
        }
        if (app.bg[i].active) {
            pthread_join(app.bg[i].thread, nullptr);
            app.bg[i].active = false;
        }
        free(app.bg[i].api_key);
        free(app.bg[i].prompt);
        for (size_t ii = 0; ii < app.bg[i].img_count; ii++) {
            free(app.bg[i].imgs[ii].mime_type);
            free(app.bg[i].imgs[ii].data_base64);
        }
        fly_blocks_destroy(&app.bg[i].blocks);
        if (app.bg[i].mu_init) {
            pthread_mutex_destroy(&app.bg[i].mu);
            app.bg[i].mu_init = false;
        }
    }
    for (int s = 0; s < 4; s++) {
        if (app.qworkers[s].mu_init) {
            pthread_mutex_lock(&app.qworkers[s].mu);
            app.qworkers[s].abort_req = true;
            if (app.qworkers[s].live_rt) fly_agent_abort(&app.qworkers[s].live_rt->agent);
            pthread_mutex_unlock(&app.qworkers[s].mu);
        }
        if (app.qworkers[s].active) {
            pthread_join(app.qworkers[s].thread, nullptr);
            app.qworkers[s].active = false;
        }
        free(app.qworkers[s].api_key);
        free(app.qworkers[s].prompt);
        if (app.qworkers[s].mu_init) {
            pthread_mutex_destroy(&app.qworkers[s].mu);
            app.qworkers[s].mu_init = false;
        }
    }
    if (app.history_worker_active) { pthread_join(app.history_worker, nullptr); app.history_worker_active = false; }
    if (app.models_worker_active) { pthread_join(app.models_worker, nullptr); app.models_worker_active = false; }
    if (app.changes_worker_active) { pthread_join(app.changes_worker, nullptr); app.changes_worker_active = false; }
    if (app.git_op_active) { pthread_join(app.git_op_worker, nullptr); app.git_op_active = false; }
    if (app.models_mu_init) {
        for (size_t i = 0; i < app.pending_models_count; i++) free(app.pending_models_list[i]);
        free(app.pending_models_list);
        pthread_mutex_destroy(&app.models_mu);
    }
    if (app.changes_mu_init) {
        fly_git_changes_free(&app.pending_git_changes);
        pthread_mutex_destroy(&app.changes_mu);
    }
    free_models_list(&app);
    fly_git_changes_free(&app.git_changes);
    for (size_t qi = 0; qi < app.prompt_queue_len; qi++) free(app.prompt_queue[qi]);
    for (int s = 0; s < 4; s++) {
        for (size_t qi = 0; qi < app.q_queue_len[s]; qi++) free(app.q_prompt_queue[s][qi]);
    }
    if (app.approval_sync_init) {
        rt->approve_tool_fn = nullptr;
        rt->approve_tool_ctx = nullptr;
        pthread_cond_destroy(&app.approval_cv);
        pthread_mutex_destroy(&app.approval_mu);
        app.approval_sync_init = false;
    }
    if (app.title_worker_active) {
        if (app.title_cancel_init) fly_cancel_trigger(&app.title_cancel);
        pthread_join(app.title_worker, nullptr);
        app.title_worker_active = false;
    }
    if (app.title_cancel_init) {
        fly_cancel_destroy(&app.title_cancel);
        app.title_cancel_init = false;
    }
    remote_disconnect_active(&app);
    fly_runtime_set_event_hook(rt, nullptr, nullptr);

    SDL_StopTextInput(window);
    clear_pending_imgs(&app);
    free(app.sel_lines);
    free(app.sessions);
    free(app.workspaces);
    free(app.fts_hits);
    free(app.outline);
    fly_favorite_record_array_free(app.favorites, app.favorite_count);
    history_free(&app.history);
    free(app.shell_cmd);
    free(app.draft_stash);
    free(app.compact_focus);
    for (size_t i = 0; i < app.blocks.count; i++) {
        if ((app.blocks.items[i].kind == FLY_BLK_IMAGE || app.blocks.items[i].kind == FLY_BLK_SVG) && app.blocks.items[i].viz_data) {
            fly_gpu_destroy_image(&app.gpu, (SDL_GPUTexture *)app.blocks.items[i].viz_data);
            app.blocks.items[i].viz_data = nullptr;
        }
    }
    for (int s = 0; s < 4; s++) fly_blocks_destroy(&app.grid_blocks[s]);
    fly_blocks_destroy(&app.blocks);
    for (int ii = 0; ii < FLY_ICON_COUNT; ii++) {
        if (app.ui_icons[ii]) { fly_gpu_destroy_image(&app.gpu, app.ui_icons[ii]); app.ui_icons[ii] = nullptr; }
    }
    if (app.cur_arrow) SDL_DestroyCursor(app.cur_arrow);
    if (app.cur_ibeam) SDL_DestroyCursor(app.cur_ibeam);
    if (app.cur_hand)  SDL_DestroyCursor(app.cur_hand);
    if (app.cur_ew)    SDL_DestroyCursor(app.cur_ew);
    if (app.cur_ns)    SDL_DestroyCursor(app.cur_ns);
    ui_ev_queue_destroy(&app.evq);
    str_arena_free(&app.sarena);
    fly_clay_destroy(&app.clay);
    fly_gpu_destroy(&app.gpu);
    fly_text_destroy(&app.te);
    if (app.hot_mod_worker_active) {
        pthread_join(app.hot_mod_worker, nullptr);
        app.hot_mod_worker_active = false;
    }
    free(app.pending_hot_result);
    app.pending_hot_result = nullptr;
    if (app.reload_worker_active) {
        pthread_join(app.reload_worker, nullptr);
        app.reload_worker_active = false;
    }
    if (!app.pending_exec_restart && rt != nullptr && !rt->opts.no_session && rt->store != nullptr) {
        (void)fly_store_session_prune_empty(rt->store, nullptr, 0);
    }
    SDL_DestroyWindow(window);
    SDL_Quit();
    return app.pending_exec_restart ? FLY_GUI_EXIT_RELOAD : 0;
}
