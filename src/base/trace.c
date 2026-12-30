#define _POSIX_C_SOURCE 200809L

#include "fly/trace.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static pthread_mutex_t     g_tr_mu = PTHREAD_MUTEX_INITIALIZER;
static fly_trace_turn_t    g_tr_ring[FLY_TRACE_TURN_CAP];
static size_t              g_tr_head = 0;
static size_t              g_tr_len = 0;
static uint64_t            g_tr_seq = 0;
static uint64_t            g_tr_turn_seq = 0;
static bool                g_tr_capture_wire = false;
static fly_trace_redact_fn g_tr_redact = nullptr;

/* Per-thread active turn sequence so background sessions never interleave spans. */
static _Thread_local uint64_t g_tls_turn_seq = 0;

/* Minimal SHA-256 (FIPS 180-4) for prompt/wire hashes and content-addressed blobs. */
static const uint32_t K256[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};
static inline uint32_t ror32(uint32_t x, unsigned n) { return (x >> n) | (x << (32u - n)); }

static void sha256_compress(uint32_t h[8], const uint8_t blk[64]) {
    uint32_t w[64];
    for (size_t j = 0; j < 16u; ++j) {
        w[j] = ((uint32_t)blk[j * 4u] << 24) | ((uint32_t)blk[j * 4u + 1u] << 16) |
               ((uint32_t)blk[j * 4u + 2u] << 8) | (uint32_t)blk[j * 4u + 3u];
    }
    for (size_t j = 16u; j < 64u; ++j) {
        uint32_t s0 = ror32(w[j - 15u], 7) ^ ror32(w[j - 15u], 18) ^ (w[j - 15u] >> 3);
        uint32_t s1 = ror32(w[j - 2u], 17) ^ ror32(w[j - 2u], 19) ^ (w[j - 2u] >> 10);
        w[j] = w[j - 16u] + s0 + w[j - 7u] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (size_t j = 0; j < 64u; ++j) {
        uint32_t S1 = ror32(e, 6) ^ ror32(e, 11) ^ ror32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = hh + S1 + ch + K256[j] + w[j];
        uint32_t S0 = ror32(a, 2) ^ ror32(a, 13) ^ ror32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;
        hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

void fly_trace_sha256_hex(const uint8_t *data, size_t len, char out_hex[65]) {
    uint32_t h[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
    };
    const uint8_t *src = data != nullptr ? data : (const uint8_t *)"";
    size_t off = 0;
    while (len - off >= 64u) {
        sha256_compress(h, src + off);
        off += 64u;
    }
    uint8_t blk[128];
    size_t rem = len - off;
    memset(blk, 0, sizeof(blk));
    if (rem > 0) memcpy(blk, src + off, rem);
    blk[rem] = 0x80u;
    size_t total = (rem >= 56u) ? 128u : 64u;
    uint64_t bits = (uint64_t)len * 8u;
    for (int k = 7; k >= 0; --k) {
        blk[total - 8u + (size_t)(7 - k)] = (uint8_t)(bits >> (k * 8));
    }
    sha256_compress(h, blk);
    if (total == 128u) sha256_compress(h, blk + 64);
    static const char HEX[] = "0123456789abcdef";
    for (size_t i = 0; i < 8u; ++i) {
        for (int k = 3; k >= 0; --k) {
            uint8_t byte = (uint8_t)(h[i] >> (k * 8));
            out_hex[i * 8u + (size_t)(3 - k) * 2u] = HEX[byte >> 4];
            out_hex[i * 8u + (size_t)(3 - k) * 2u + 1u] = HEX[byte & 0x0fu];
        }
    }
    out_hex[64] = '\0';
}

static uint64_t wall_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)(ts.tv_nsec / 1000000l);
}

uint64_t fly_trace_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)(ts.tv_nsec / 1000l);
}

static void free_turn_payloads(fly_trace_turn_t *t) {
    for (size_t i = 0; i < t->span_count; i++) {
        free(t->spans[i].payload);
        t->spans[i].payload = nullptr;
    }
}

static void copy_turn_deep(fly_trace_turn_t *dst, const fly_trace_turn_t *src) {
    *dst = *src;
    for (size_t i = 0; i < dst->span_count; i++) {
        if (src->spans[i].payload) {
            size_t len = strlen(src->spans[i].payload);
            char *copy = malloc(len + 1u);
            if (copy) {
                memcpy(copy, src->spans[i].payload, len + 1u);
                dst->spans[i].payload = copy;
            } else {
                dst->spans[i].payload = nullptr;
            }
        }
    }
}

void fly_trace_set_capture_wire(bool enabled) {
    pthread_mutex_lock(&g_tr_mu);
    g_tr_capture_wire = enabled;
    g_tr_seq++;
    pthread_mutex_unlock(&g_tr_mu);
}

bool fly_trace_capture_wire(void) {
    pthread_mutex_lock(&g_tr_mu);
    bool v = g_tr_capture_wire;
    pthread_mutex_unlock(&g_tr_mu);
    return v;
}

void fly_trace_set_redactor(fly_trace_redact_fn fn) {
    pthread_mutex_lock(&g_tr_mu);
    g_tr_redact = fn;
    pthread_mutex_unlock(&g_tr_mu);
}

uint64_t fly_trace_turn_begin(const char *session_id, const char *model, const char *prompt) {
    pthread_mutex_lock(&g_tr_mu);
    fly_trace_turn_t *slot = &g_tr_ring[g_tr_head];
    free_turn_payloads(slot);
    memset(slot, 0, sizeof(*slot));
    slot->seq = ++g_tr_turn_seq;
    slot->started_ms = wall_now_ms();
    slot->start_us = fly_trace_now_us();
    slot->active = true;
    slot->wire_captured = g_tr_capture_wire;
    snprintf(slot->status, sizeof(slot->status), "live");
    if (session_id) snprintf(slot->session_id, sizeof(slot->session_id), "%s", session_id);
    if (model) snprintf(slot->model, sizeof(slot->model), "%s", model);
    if (prompt) {
        snprintf(slot->prompt, sizeof(slot->prompt), "%s", prompt);
        for (char *p = slot->prompt; *p; p++) if (*p == '\n' || *p == '\r' || *p == '\t') *p = ' ';
        if (g_tr_redact) g_tr_redact(slot->prompt, strlen(slot->prompt));
    }
    g_tr_head = (g_tr_head + 1u) % FLY_TRACE_TURN_CAP;
    if (g_tr_len < FLY_TRACE_TURN_CAP) g_tr_len++;
    g_tr_seq++;
    uint64_t id = slot->seq;
    g_tls_turn_seq = id;
    pthread_mutex_unlock(&g_tr_mu);
    return id;
}

static fly_trace_turn_t *cur_turn_locked(void) {
    if (g_tr_len == 0 || g_tls_turn_seq == 0) return nullptr;
    for (size_t i = 0; i < g_tr_len; i++) {
        size_t idx = (g_tr_head + FLY_TRACE_TURN_CAP - 1u - i) % FLY_TRACE_TURN_CAP;
        if (g_tr_ring[idx].seq == g_tls_turn_seq) {
            return &g_tr_ring[idx];
        }
    }
    return nullptr;
}

void fly_trace_turn_set_meta(const char *provider, const char *tool_mode, const char *prompt_hash) {
    pthread_mutex_lock(&g_tr_mu);
    fly_trace_turn_t *t = cur_turn_locked();
    if (t && t->active) {
        if (provider && provider[0]) snprintf(t->provider, sizeof(t->provider), "%s", provider);
        if (tool_mode && tool_mode[0]) snprintf(t->tool_mode, sizeof(t->tool_mode), "%s", tool_mode);
        if (prompt_hash && prompt_hash[0]) snprintf(t->prompt_hash, sizeof(t->prompt_hash), "%s", prompt_hash);
        g_tr_seq++;
    }
    pthread_mutex_unlock(&g_tr_mu);
}

void fly_trace_turn_set_entry(const char *entry_id) {
    if (!entry_id || !entry_id[0]) return;
    pthread_mutex_lock(&g_tr_mu);
    fly_trace_turn_t *t = cur_turn_locked();
    if (t && t->active) {
        snprintf(t->entry_id, sizeof(t->entry_id), "%s", entry_id);
        g_tr_seq++;
    }
    pthread_mutex_unlock(&g_tr_mu);
}

void fly_trace_turn_set_status(const char *status, double cost_total) {
    pthread_mutex_lock(&g_tr_mu);
    fly_trace_turn_t *t = cur_turn_locked();
    if (t && t->active) {
        if (status && status[0]) snprintf(t->status, sizeof(t->status), "%s", status);
        if (cost_total > 0.0) t->cost_total = cost_total;
        g_tr_seq++;
    }
    pthread_mutex_unlock(&g_tr_mu);
}

void fly_trace_turn_mark_ttft(void) {
    pthread_mutex_lock(&g_tr_mu);
    fly_trace_turn_t *t = cur_turn_locked();
    if (t && t->active && t->ttft_us == 0) {
        t->ttft_us = fly_trace_now_us() - t->start_us;
        g_tr_seq++;
    }
    pthread_mutex_unlock(&g_tr_mu);
}

static bool turn_end_locked(fly_trace_turn_t *out) {
    fly_trace_turn_t *t = cur_turn_locked();
    if (!t || !t->active) {
        g_tls_turn_seq = 0;
        return false;
    }
    t->end_us = fly_trace_now_us();
    t->active = false;
    if (strcmp(t->status, "live") == 0) {
        snprintf(t->status, sizeof(t->status), "ok");
    }
    g_tr_seq++;
    if (out) copy_turn_deep(out, t);
    g_tls_turn_seq = 0;
    return true;
}

void fly_trace_turn_end(void) {
    pthread_mutex_lock(&g_tr_mu);
    (void)turn_end_locked(nullptr);
    pthread_mutex_unlock(&g_tr_mu);
}

bool fly_trace_turn_end_snapshot(fly_trace_turn_t *out) {
    if (out) memset(out, 0, sizeof(*out));
    pthread_mutex_lock(&g_tr_mu);
    bool ok = turn_end_locked(out);
    pthread_mutex_unlock(&g_tr_mu);
    return ok;
}

void fly_trace_span_add(const fly_trace_span_t *span, const char *payload, size_t payload_len) {
    if (!span) return;
    char wsha[65] = { 0 };
    if (span->cat == FLY_TRACE_CAT_WIRE && payload && payload_len > 0 && !span->wire_sha256[0]) {
        fly_trace_sha256_hex((const uint8_t *)payload, payload_len, wsha);
    }
    pthread_mutex_lock(&g_tr_mu);
    fly_trace_turn_t *t = cur_turn_locked();
    if (!t || !t->active) {
        pthread_mutex_unlock(&g_tr_mu);
        return;
    }
    if (t->span_count >= FLY_TRACE_SPAN_CAP) {
        t->dropped_spans++;
        g_tr_seq++;
        pthread_mutex_unlock(&g_tr_mu);
        return;
    }
    fly_trace_span_t *dst = &t->spans[t->span_count++];
    *dst = *span;
    dst->payload = nullptr;
    dst->payload_truncated = false;
    if (wsha[0]) memcpy(dst->wire_sha256, wsha, 65u);
    uint64_t now = fly_trace_now_us();
    if (dst->start_us == 0) dst->start_us = now;
    if (dst->end_us == 0) dst->end_us = now;
    if (g_tr_redact) g_tr_redact(dst->detail, strlen(dst->detail));
    if (payload && payload_len > 0 && g_tr_capture_wire) {
        size_t keep = payload_len;
        if (keep > FLY_TRACE_WIRE_MAX) {
            keep = FLY_TRACE_WIRE_MAX;
            dst->payload_truncated = true;
        }
        char *copy = malloc(keep + 1u);
        if (copy) {
            memcpy(copy, payload, keep);
            copy[keep] = '\0';
            if (g_tr_redact) g_tr_redact(copy, keep);
            dst->payload = copy;
            t->wire_captured = true;
        }
    }
    g_tr_seq++;
    pthread_mutex_unlock(&g_tr_mu);
}

void fly_trace_span_simple(
    fly_trace_cat_t    cat,
    fly_trace_status_t status,
    const char        *title,
    const char        *fmt,
    ...
) {
    fly_trace_span_t s = {};
    s.cat = cat;
    s.status = status;
    uint64_t now = fly_trace_now_us();
    s.start_us = now;
    s.end_us = now;
    if (title) snprintf(s.title, sizeof(s.title), "%s", title);
    if (fmt) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(s.detail, sizeof(s.detail), fmt, ap);
        va_end(ap);
    }
    fly_trace_span_add(&s, nullptr, 0);
}

size_t fly_trace_turn_count(void) {
    pthread_mutex_lock(&g_tr_mu);
    size_t n = g_tr_len;
    pthread_mutex_unlock(&g_tr_mu);
    return n;
}

uint64_t fly_trace_seq(void) {
    pthread_mutex_lock(&g_tr_mu);
    uint64_t s = g_tr_seq;
    pthread_mutex_unlock(&g_tr_mu);
    return s;
}

bool fly_trace_snapshot_turn(size_t rev_index, fly_trace_turn_t *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    pthread_mutex_lock(&g_tr_mu);
    if (rev_index >= g_tr_len) {
        pthread_mutex_unlock(&g_tr_mu);
        return false;
    }
    size_t idx = (g_tr_head + FLY_TRACE_TURN_CAP - 1u - rev_index) % FLY_TRACE_TURN_CAP;
    copy_turn_deep(out, &g_tr_ring[idx]);
    pthread_mutex_unlock(&g_tr_mu);
    return true;
}

bool fly_trace_snapshot_session_active(const char *session_id, fly_trace_turn_t *out) {
    if (!out || !session_id || !session_id[0]) return false;
    memset(out, 0, sizeof(*out));
    pthread_mutex_lock(&g_tr_mu);
    for (size_t i = 0; i < g_tr_len; i++) {
        size_t idx = (g_tr_head + FLY_TRACE_TURN_CAP - 1u - i) % FLY_TRACE_TURN_CAP;
        if (g_tr_ring[idx].active && strcmp(g_tr_ring[idx].session_id, session_id) == 0) {
            copy_turn_deep(out, &g_tr_ring[idx]);
            pthread_mutex_unlock(&g_tr_mu);
            return true;
        }
    }
    pthread_mutex_unlock(&g_tr_mu);
    return false;
}

void fly_trace_turn_free(fly_trace_turn_t *t) {
    if (!t) return;
    free_turn_payloads(t);
    t->span_count = 0;
}

void fly_trace_clear(void) {
    pthread_mutex_lock(&g_tr_mu);
    for (size_t i = 0; i < FLY_TRACE_TURN_CAP; i++) {
        free_turn_payloads(&g_tr_ring[i]);
        memset(&g_tr_ring[i], 0, sizeof(g_tr_ring[i]));
    }
    g_tr_head = 0;
    g_tr_len = 0;
    g_tr_seq++;
    g_tls_turn_seq = 0;
    pthread_mutex_unlock(&g_tr_mu);
}
