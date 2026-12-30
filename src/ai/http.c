#define _POSIX_C_SOURCE 200809L

#include "fly/http.h"

#ifdef FLY_HAVE_MINIZ
#include "miniz.h"
#endif

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static bool ascii_ieq_n(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) {
            return false;
        }
    }
    return true;
}

static bool ascii_contains_i(const char *hay, size_t hay_len, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0 || hay_len < nlen) return false;
    for (size_t i = 0; i + nlen <= hay_len; ++i) {
        if (ascii_ieq_n(hay + i, needle, nlen)) return true;
    }
    return false;
}

fly_status_t fly_url_parse(const char *url, fly_url_t *out) {
    if (url == nullptr || out == nullptr) {
        return FLY_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));

    const char *p = url;
    if (strncmp(p, "https://", 8) == 0) {
        out->is_tls = true;
        out->port = 443;
        p += 8;
    } else if (strncmp(p, "http://", 7) == 0) {
        out->is_tls = false;
        out->port = 80;
        p += 7;
    } else {
        return FLY_ERR_PARSE;
    }

    const char *path_start = strchr(p, '/');
    const char *query_start = strchr(p, '?');
    const char *auth_end = path_start;
    if (auth_end == nullptr || (query_start != nullptr && query_start < auth_end)) {
        auth_end = query_start;
    }
    if (auth_end == nullptr) {
        auth_end = p + strlen(p);
    }

    if (auth_end == p) {
        return FLY_ERR_PARSE;
    }

    const char *host_start = p;
    const char *host_end = auth_end;

    if (*p == '[') {
        const char *rb = memchr(p, ']', (size_t)(auth_end - p));
        if (rb == nullptr) return FLY_ERR_PARSE;
        host_start = p + 1;
        host_end = rb;
        if (rb + 1 < auth_end) {
            if (rb[1] != ':') return FLY_ERR_PARSE;
            char *end = nullptr;
            unsigned long port = strtoul(rb + 2, &end, 10);
            if (end != auth_end || port == 0 || port > 65535ul) return FLY_ERR_PARSE;
            out->port = (uint16_t)port;
        }
    } else {
        const char *colon = memchr(p, ':', (size_t)(auth_end - p));
        if (colon != nullptr) {
            host_end = colon;
            char *end = nullptr;
            unsigned long port = strtoul(colon + 1, &end, 10);
            if (end != auth_end || port == 0 || port > 65535ul) return FLY_ERR_PARSE;
            out->port = (uint16_t)port;
        }
    }

    size_t hlen = (size_t)(host_end - host_start);
    if (hlen == 0 || hlen >= sizeof(out->host)) {
        return FLY_ERR_PARSE;
    }
    memcpy(out->host, host_start, hlen);
    out->host[hlen] = '\0';

    if (*auth_end == '\0') {
        out->path[0] = '/';
        out->path[1] = '\0';
    } else if (*auth_end == '?') {
        int n = snprintf(out->path, sizeof(out->path), "/%s", auth_end);
        if (n < 0 || (size_t)n >= sizeof(out->path)) return FLY_ERR_PARSE;
    } else {
        size_t plen = strlen(auth_end);
        if (plen >= sizeof(out->path)) return FLY_ERR_PARSE;
        memcpy(out->path, auth_end, plen + 1);
    }

    return FLY_OK;
}

bool fly_http_is_retryable_status(int status) {
    return status == 408 || status == 429 || status == 500 || status == 502 || status == 503 || status == 504 || status == 529;
}

uint32_t fly_http_retry_delay_ms(
    uint32_t attempt,
    uint32_t base_delay_ms,
    uint32_t max_delay_ms,
    uint32_t server_retry_after_ms
) {
    if (base_delay_ms == 0) base_delay_ms = 2000u;
    if (max_delay_ms == 0) max_delay_ms = 60000u;
    if (server_retry_after_ms > 0) {
        return server_retry_after_ms <= max_delay_ms ? server_retry_after_ms : max_delay_ms;
    }
    uint64_t delay = base_delay_ms;
    for (uint32_t i = 0; i < attempt && delay < max_delay_ms; ++i) {
        delay *= 2u;
    }
    return delay <= max_delay_ms ? (uint32_t)delay : max_delay_ms;
}

static fly_status_t wait_socket(int fd, short events, fly_cancel_t *cancel, uint32_t timeout_ms) {
    struct pollfd pfds[2];
    nfds_t nfds = 1;
    pfds[0].fd = fd;
    pfds[0].events = events;
    pfds[0].revents = 0;
    int cfd = fly_cancel_fd(cancel);
    if (cfd >= 0) {
        pfds[1].fd = cfd;
        pfds[1].events = POLLIN;
        pfds[1].revents = 0;
        nfds = 2;
    }
    int timeout = timeout_ms > 0 ? (int)timeout_ms : -1;
    for (;;) {
        if (fly_cancel_is_cancelled(cancel)) return FLY_ERR_ABORTED;
        int rc = poll(pfds, nfds, timeout);
        if (rc < 0) {
            if (errno == EINTR) continue;
            return FLY_ERR_IO;
        }
        if (rc == 0) return FLY_ERR_IO;
        if (nfds == 2 && (pfds[1].revents & (POLLIN | POLLERR | POLLHUP))) return FLY_ERR_ABORTED;
        if (pfds[0].revents & (events | POLLERR | POLLHUP | POLLNVAL)) return FLY_OK;
    }
}

static fly_status_t connect_tcp(const fly_url_t *u, fly_cancel_t *cancel, uint32_t timeout_ms, int *out_fd, char *err_buf, size_t err_size) {
    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%u", (unsigned)u->port);

    struct addrinfo hints = {};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo *res = nullptr;
    int grc = getaddrinfo(u->host, port_str, &hints, &res);
    if (grc != 0) {
        if (err_buf != nullptr && err_size > 0) snprintf(err_buf, err_size, "DNS lookup failed for %s: %s", u->host, gai_strerror(grc));
        return FLY_ERR_IO;
    }

    int fd = -1;
    for (struct addrinfo *ai = res; ai != nullptr; ai = ai->ai_next) {
        if (fly_cancel_is_cancelled(cancel)) {
            freeaddrinfo(res);
            return FLY_ERR_ABORTED;
        }
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;

        int fl = fcntl(fd, F_GETFL, 0);
        if (fl >= 0) (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
        int fdfl = fcntl(fd, F_GETFD, 0);
        if (fdfl >= 0) (void)fcntl(fd, F_SETFD, fdfl | FD_CLOEXEC);

        int crc = connect(fd, ai->ai_addr, ai->ai_addrlen);
        if (crc == 0) {
            break;
        }
        if (errno == EINPROGRESS) {
            fly_status_t wst = wait_socket(fd, POLLOUT, cancel, timeout_ms);
            if (wst == FLY_ERR_ABORTED) {
                close(fd);
                freeaddrinfo(res);
                return FLY_ERR_ABORTED;
            }
            if (wst == FLY_OK) {
                int so_err = 0;
                socklen_t slen = sizeof(so_err);
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) == 0 && so_err == 0) {
                    break;
                }
            }
        }
        close(fd);
        fd = -1;
    }

    freeaddrinfo(res);
    if (fd < 0) {
        if (err_buf != nullptr && err_size > 0) snprintf(err_buf, err_size, "TCP connect failed to %s:%u", u->host, (unsigned)u->port);
        return FLY_ERR_IO;
    }
    *out_fd = fd;
    return FLY_OK;
}

typedef struct {
    int             sock_fd;
    fly_tls_conn_t *tls;
    fly_cancel_t   *cancel;
    uint32_t        read_timeout_ms;
} conn_io_t;

static fly_status_t conn_write_all(conn_io_t *io, const void *buf, size_t len) {
    if (io->tls != nullptr) {
        size_t wrote = 0;
        return fly_tls_write(io->tls, buf, len, io->cancel, io->read_timeout_ms, &wrote);
    }
    const char *p = (const char *)buf;
    size_t sent = 0;
    while (sent < len) {
        if (fly_cancel_is_cancelled(io->cancel)) return FLY_ERR_ABORTED;
        ssize_t n = send(io->sock_fd, p + sent, len - sent, 0);
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            fly_status_t wst = wait_socket(io->sock_fd, POLLOUT, io->cancel, io->read_timeout_ms);
            if (wst != FLY_OK) return wst;
            continue;
        }
        return FLY_ERR_IO;
    }
    return FLY_OK;
}

static fly_status_t conn_read_some(conn_io_t *io, void *buf, size_t cap, size_t *out_n) {
    if (io->tls != nullptr) {
        return fly_tls_read(io->tls, buf, cap, io->cancel, io->read_timeout_ms, out_n);
    }
    *out_n = 0;
    for (;;) {
        if (fly_cancel_is_cancelled(io->cancel)) return FLY_ERR_ABORTED;
        ssize_t n = recv(io->sock_fd, buf, cap, 0);
        if (n > 0) {
            *out_n = (size_t)n;
            return FLY_OK;
        }
        if (n == 0) {
            *out_n = 0;
            return FLY_OK;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            fly_status_t wst = wait_socket(io->sock_fd, POLLIN, io->cancel, io->read_timeout_ms);
            if (wst != FLY_OK) return wst;
            continue;
        }
        return FLY_ERR_IO;
    }
}

static fly_status_t parse_response_headers(const char *hdr, size_t hdr_len, fly_http_response_t *out) {
    memset(out, 0, sizeof(*out));
    const char *line_end = strstr(hdr, "\r\n");
    if (line_end == nullptr || line_end > hdr + hdr_len) return FLY_ERR_PARSE;

    const char *sp = memchr(hdr, ' ', (size_t)(line_end - hdr));
    if (sp == nullptr) return FLY_ERR_PARSE;
    out->status = atoi(sp + 1);
    if (out->status <= 0) return FLY_ERR_PARSE;

    const char *p = line_end + 2;
    const char *end = hdr + hdr_len;
    while (p < end) {
        const char *nl = strstr(p, "\r\n");
        if (nl == nullptr || nl == p) break;
        const char *colon = memchr(p, ':', (size_t)(nl - p));
        if (colon != nullptr) {
            size_t nlen = (size_t)(colon - p);
            const char *v = colon + 1;
            while (v < nl && (*v == ' ' || *v == '\t')) ++v;
            size_t vlen = (size_t)(nl - v);
            if (nlen == 17 && ascii_ieq_n(p, "transfer-encoding", 17)) {
                if (ascii_contains_i(v, vlen, "chunked")) {
                    out->is_chunked = true;
                }
            } else if (nlen == 16 && ascii_ieq_n(p, "content-encoding", 16)) {
                if (ascii_contains_i(v, vlen, "gzip")) {
                    out->content_encoding = 1;
                } else if (ascii_contains_i(v, vlen, "deflate")) {
                    out->content_encoding = 2;
                }
            } else if (nlen == 8 && ascii_ieq_n(p, "location", 8)) {
                size_t cl = vlen < sizeof(out->location) - 1 ? vlen : sizeof(out->location) - 1;
                memcpy(out->location, v, cl);
                out->location[cl] = '\0';
            } else if (nlen == 14 && ascii_ieq_n(p, "content-length", 14)) {
                char tmp[32];
                size_t cl = vlen < sizeof(tmp) - 1 ? vlen : sizeof(tmp) - 1;
                memcpy(tmp, v, cl);
                tmp[cl] = '\0';
                out->has_content_length = true;
                out->content_length = strtoull(tmp, nullptr, 10);
            } else if (nlen == 11 && ascii_ieq_n(p, "retry-after", 11)) {
                char tmp[32];
                size_t cl = vlen < sizeof(tmp) - 1 ? vlen : sizeof(tmp) - 1;
                memcpy(tmp, v, cl);
                tmp[cl] = '\0';
                unsigned long secs = strtoul(tmp, nullptr, 10);
                if (secs > 0 && secs <= 3600ul) {
                    out->retry_after_ms = (uint32_t)(secs * 1000ul);
                }
            }
        }
        p = nl + 2;
    }
    return FLY_OK;
}

typedef enum : uint8_t {
    CHK_SIZE = 0,
    CHK_DATA,
    CHK_DATA_CR,
    CHK_DATA_LF,
    CHK_DONE,
} chunk_state_t;

typedef struct {
    chunk_state_t     state;
    size_t            remaining;
    fly_buf_t         size_line;
    fly_http_chunk_fn on_chunk;
    void             *cb_ctx;
} chunk_decoder_t;

static fly_status_t chunk_feed(chunk_decoder_t *d, const char *data, size_t len) {
    size_t i = 0;
    while (i < len && d->state != CHK_DONE) {
        switch (d->state) {
            case CHK_SIZE: {
                char c = data[i++];
                if (c == '\r') continue;
                if (c == '\n') {
                    char *s = d->size_line.data;
                    if (s != nullptr) {
                        char *semi = strchr(s, ';');
                        if (semi != nullptr) *semi = '\0';
                        d->remaining = (size_t)strtoull(s, nullptr, 16);
                    } else {
                        d->remaining = 0;
                    }
                    fly_buf_reset(&d->size_line);
                    d->state = (d->remaining == 0) ? CHK_DONE : CHK_DATA;
                    break;
                }
                fly_status_t st = fly_buf_append_ch(&d->size_line, c);
                if (st != FLY_OK) return st;
                break;
            }
            case CHK_DATA: {
                size_t avail = len - i;
                size_t take = avail < d->remaining ? avail : d->remaining;
                if (take > 0 && d->on_chunk != nullptr) {
                    if (d->on_chunk(data + i, take, d->cb_ctx) != 0) return FLY_ERR_ABORTED;
                }
                i += take;
                d->remaining -= take;
                if (d->remaining == 0) d->state = CHK_DATA_CR;
                break;
            }
            case CHK_DATA_CR: {
                char c = data[i++];
                if (c == '\r') {
                    d->state = CHK_DATA_LF;
                } else if (c == '\n') {
                    d->state = CHK_SIZE;
                } else {
                    return FLY_ERR_PARSE;
                }
                break;
            }
            case CHK_DATA_LF: {
                char c = data[i++];
                if (c != '\n') return FLY_ERR_PARSE;
                d->state = CHK_SIZE;
                break;
            }
            case CHK_DONE:
                break;
        }
    }
    return FLY_OK;
}

static bool is_redirect_status(int status) {
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

static bool resolve_redirect_url(const fly_url_t *base, const char *loc, char *out, size_t cap) {
    if (loc == nullptr || loc[0] == '\0' || cap < 16) return false;
    if (strncmp(loc, "http://", 7) == 0 || strncmp(loc, "https://", 8) == 0) {
        int n = snprintf(out, cap, "%s", loc);
        return n > 0 && (size_t)n < cap;
    }
    const char *scheme = base->is_tls ? "https" : "http";
    if (strncmp(loc, "//", 2) == 0) {
        int n = snprintf(out, cap, "%s:%s", scheme, loc);
        return n > 0 && (size_t)n < cap;
    }
    bool def_port = (base->is_tls && base->port == 443) || (!base->is_tls && base->port == 80);
    if (loc[0] == '/') {
        int n = def_port
            ? snprintf(out, cap, "%s://%s%s", scheme, base->host, loc)
            : snprintf(out, cap, "%s://%s:%u%s", scheme, base->host, (unsigned)base->port, loc);
        return n > 0 && (size_t)n < cap;
    }
    char dir[2048];
    snprintf(dir, sizeof(dir), "%s", base->path[0] ? base->path : "/");
    char *q = strchr(dir, '?');
    if (q != nullptr) *q = '\0';
    char *sl = strrchr(dir, '/');
    if (sl != nullptr) sl[1] = '\0';
    else snprintf(dir, sizeof(dir), "/");
    int n = def_port
        ? snprintf(out, cap, "%s://%s%s%s", scheme, base->host, dir, loc)
        : snprintf(out, cap, "%s://%s:%u%s%s", scheme, base->host, (unsigned)base->port, dir, loc);
    return n > 0 && (size_t)n < cap;
}

fly_status_t fly_http_request_stream(
    fly_tls_ctx_t            *tls_ctx,
    const fly_http_request_t *req,
    fly_cancel_t             *cancel,
    fly_http_response_fn      on_response,
    fly_http_chunk_fn         on_chunk,
    void                     *cb_ctx,
    char                     *err_buf,
    size_t                    err_size
) {
    if (req == nullptr || req->url == nullptr) return FLY_ERR_INVALID_ARG;

    char cur_url[2304];
    snprintf(cur_url, sizeof(cur_url), "%s", req->url);
    const char *method = (req->method != nullptr && req->method[0] != '\0') ? req->method : "POST";
    const void *cur_body = req->body;
    size_t cur_body_len = req->body_len;

    for (int hop = 0; hop <= 5; hop++) {
        fly_url_t u;
        fly_status_t st = fly_url_parse(cur_url, &u);
        if (st != FLY_OK) {
            if (err_buf != nullptr && err_size > 0) snprintf(err_buf, err_size, "invalid URL: %s", cur_url);
            return st;
        }
        if (u.is_tls && tls_ctx == nullptr) {
            if (err_buf != nullptr && err_size > 0) snprintf(err_buf, err_size, "TLS context required for https:// URL");
            return FLY_ERR_UNSUPPORTED;
        }

        uint32_t conn_to = req->connect_timeout_ms > 0 ? req->connect_timeout_ms : 15000u;
        uint32_t read_to = req->read_timeout_ms > 0 ? req->read_timeout_ms : 60000u;

        int sock_fd = -1;
        st = connect_tcp(&u, cancel, conn_to, &sock_fd, err_buf, err_size);
        if (st != FLY_OK) return st;

        conn_io_t io = { .sock_fd = sock_fd, .tls = nullptr, .cancel = cancel, .read_timeout_ms = read_to };

        if (u.is_tls) {
            st = fly_tls_connect(tls_ctx, sock_fd, u.host, cancel, conn_to, &io.tls, err_buf, err_size);
            if (st != FLY_OK) {
                close(sock_fd);
                return st;
            }
        }

        /* Build HTTP/1.1 request. */
        fly_buf_t wire;
        fly_buf_init(&wire);
        bool default_port = (u.is_tls && u.port == 443) || (!u.is_tls && u.port == 80);
        if (default_port) {
            st = fly_buf_append_fmt(&wire, "%s %s HTTP/1.1\r\nHost: %s\r\n", method, u.path, u.host);
        } else {
            st = fly_buf_append_fmt(&wire, "%s %s HTTP/1.1\r\nHost: %s:%u\r\n", method, u.path, u.host, (unsigned)u.port);
        }
        if (st == FLY_OK) st = fly_buf_append_cstr(&wire, "Connection: close\r\n");
#ifdef FLY_HAVE_MINIZ
        {
            bool has_ae = false;
            for (size_t i = 0; i < req->headers_len; ++i) {
                if (req->headers[i].name != nullptr && strlen(req->headers[i].name) == 15 &&
                    ascii_ieq_n(req->headers[i].name, "accept-encoding", 15)) {
                    has_ae = true;
                    break;
                }
            }
            /* Request gzip/deflate on GET fetches (leaves streaming LLM SSE POSTs uncompressed). */
            if (!has_ae && strcmp(method, "GET") == 0 && st == FLY_OK) {
                st = fly_buf_append_cstr(&wire, "Accept-Encoding: gzip, deflate\r\n");
            }
        }
#endif
        if (st == FLY_OK && cur_body_len > 0) {
            st = fly_buf_append_fmt(&wire, "Content-Length: %zu\r\n", cur_body_len);
        }
        for (size_t i = 0; st == FLY_OK && i < req->headers_len; ++i) {
            st = fly_buf_append_fmt(&wire, "%s: %s\r\n", req->headers[i].name, req->headers[i].value);
        }
        if (st == FLY_OK) st = fly_buf_append_cstr(&wire, "\r\n");
        if (st == FLY_OK) st = conn_write_all(&io, wire.data, wire.len);
        fly_buf_free(&wire);
        if (st == FLY_OK && cur_body_len > 0 && cur_body != nullptr) {
            st = conn_write_all(&io, cur_body, cur_body_len);
        }
        if (st != FLY_OK) {
            if (io.tls != nullptr) fly_tls_close(io.tls);
            close(sock_fd);
            return st;
        }

        /* Read headers until \r\n\r\n. */
        fly_buf_t hdr_buf;
        fly_buf_init(&hdr_buf);
        char rbuf[4096];
        const char *body_rem = nullptr;
        size_t body_rem_len = 0;
        bool got_headers = false;

        while (!got_headers) {
            size_t n = 0;
            st = conn_read_some(&io, rbuf, sizeof(rbuf), &n);
            if (st != FLY_OK) break;
            if (n == 0) {
                st = FLY_ERR_PARSE;
                if (err_buf != nullptr && err_size > 0) snprintf(err_buf, err_size, "EOF before HTTP headers");
                break;
            }
            st = fly_buf_append(&hdr_buf, rbuf, n);
            if (st != FLY_OK) break;

            char *sep = strstr(hdr_buf.data, "\r\n\r\n");
            if (sep != nullptr) {
                got_headers = true;
                body_rem = sep + 4;
                body_rem_len = hdr_buf.len - (size_t)((sep + 4) - hdr_buf.data);
                break;
            }
            if (hdr_buf.len > 65536u) {
                st = FLY_ERR_PARSE;
                break;
            }
        }

        fly_http_response_t resp = {};
        if (st == FLY_OK) {
            st = parse_response_headers(hdr_buf.data, (size_t)(body_rem - hdr_buf.data), &resp);
        }
        if (st == FLY_OK && is_redirect_status(resp.status) && resp.location[0] != '\0' && hop < 5) {
            char next_url[2304];
            if (resolve_redirect_url(&u, resp.location, next_url, sizeof(next_url))) {
                fly_buf_free(&hdr_buf);
                if (io.tls != nullptr) fly_tls_close(io.tls);
                close(sock_fd);
                snprintf(cur_url, sizeof(cur_url), "%s", next_url);
                if (resp.status == 303 || ((resp.status == 301 || resp.status == 302) && strcmp(method, "GET") != 0)) {
                    method = "GET";
                    cur_body = nullptr;
                    cur_body_len = 0;
                }
                continue;
            }
        }
        if (st == FLY_OK && on_response != nullptr) {
            if (on_response(&resp, cb_ctx) != 0) {
                st = FLY_ERR_ABORTED;
            }
        }

    if (st == FLY_OK) {
#ifdef FLY_HAVE_MINIZ
        fly_buf_t enc_buf;
        fly_buf_init(&enc_buf);
        bool use_inflate = (resp.content_encoding == 1 || resp.content_encoding == 2) && on_chunk != nullptr;
        fly_http_chunk_fn eff_chunk = on_chunk;
        void *eff_ctx = cb_ctx;
        if (use_inflate) {
            eff_chunk = nullptr;
            eff_ctx = nullptr;
        }
#else
        fly_http_chunk_fn eff_chunk = on_chunk;
        void *eff_ctx = cb_ctx;
#endif
        if (resp.is_chunked) {
#ifdef FLY_HAVE_MINIZ
            if (use_inflate) {
                chunk_decoder_t dec = { .state = CHK_SIZE, .on_chunk = nullptr, .cb_ctx = nullptr };
                fly_buf_init(&dec.size_line);
                /* Buffer chunked compressed body safely (max 8 MiB). */
                size_t i = 0;
                const char *src = body_rem;
                size_t slen = body_rem_len;
                bool first = true;
                while (st == FLY_OK && dec.state != CHK_DONE) {
                    if (!first) {
                        size_t n = 0;
                        st = conn_read_some(&io, rbuf, sizeof(rbuf), &n);
                        if (st != FLY_OK || n == 0) break;
                        src = rbuf;
                        slen = n;
                    }
                    first = false;
                    i = 0;
                    while (i < slen && dec.state != CHK_DONE) {
                        switch (dec.state) {
                            case CHK_SIZE: {
                                char c = src[i++];
                                if (c == '\r') continue;
                                if (c == '\n') {
                                    char *s = dec.size_line.data;
                                    if (s != nullptr) {
                                        char *semi = strchr(s, ';');
                                        if (semi) *semi = '\0';
                                        dec.remaining = (size_t)strtoull(s, nullptr, 16);
                                    } else {
                                        dec.remaining = 0;
                                    }
                                    fly_buf_reset(&dec.size_line);
                                    dec.state = (dec.remaining == 0) ? CHK_DONE : CHK_DATA;
                                    break;
                                }
                                st = fly_buf_append_ch(&dec.size_line, c);
                                if (st != FLY_OK) break;
                                break;
                            }
                            case CHK_DATA: {
                                size_t avail = slen - i;
                                size_t take = avail < dec.remaining ? avail : dec.remaining;
                                if (enc_buf.len + take > 8u * 1024u * 1024u) { st = FLY_ERR_IO; break; }
                                st = fly_buf_append(&enc_buf, src + i, take);
                                i += take;
                                dec.remaining -= take;
                                if (dec.remaining == 0) dec.state = CHK_DATA_CR;
                                break;
                            }
                            case CHK_DATA_CR: {
                                char c = src[i++];
                                if (c == '\r') dec.state = CHK_DATA_LF;
                                else if (c == '\n') dec.state = CHK_SIZE;
                                else st = FLY_ERR_PARSE;
                                break;
                            }
                            case CHK_DATA_LF: {
                                char c = src[i++];
                                if (c != '\n') st = FLY_ERR_PARSE;
                                else dec.state = CHK_SIZE;
                                break;
                            }
                            case CHK_DONE:
                                break;
                        }
                        if (st != FLY_OK) break;
                    }
                }
                fly_buf_free(&dec.size_line);
            } else
#endif
            {
                chunk_decoder_t dec = { .state = CHK_SIZE, .on_chunk = eff_chunk, .cb_ctx = eff_ctx };
                fly_buf_init(&dec.size_line);
                if (body_rem_len > 0) {
                    st = chunk_feed(&dec, body_rem, body_rem_len);
                }
                while (st == FLY_OK && dec.state != CHK_DONE) {
                    size_t n = 0;
                    st = conn_read_some(&io, rbuf, sizeof(rbuf), &n);
                    if (st != FLY_OK || n == 0) break;
                    st = chunk_feed(&dec, rbuf, n);
                }
                fly_buf_free(&dec.size_line);
            }
        } else {
            uint64_t total = 0;
            if (body_rem_len > 0) {
                size_t take = body_rem_len;
                if (resp.has_content_length && take > resp.content_length) take = (size_t)resp.content_length;
#ifdef FLY_HAVE_MINIZ
                if (use_inflate) {
                    if (enc_buf.len + take > 8u * 1024u * 1024u) st = FLY_ERR_IO;
                    else st = fly_buf_append(&enc_buf, body_rem, take);
                } else
#endif
                if (eff_chunk != nullptr && take > 0 && eff_chunk(body_rem, take, eff_ctx) != 0) st = FLY_ERR_ABORTED;
                total += take;
            }
            while (st == FLY_OK && (!resp.has_content_length || total < resp.content_length)) {
                size_t n = 0;
                st = conn_read_some(&io, rbuf, sizeof(rbuf), &n);
                if (st != FLY_OK || n == 0) break;
                size_t take = n;
                if (resp.has_content_length && total + take > resp.content_length) {
                    take = (size_t)(resp.content_length - total);
                }
#ifdef FLY_HAVE_MINIZ
                if (use_inflate) {
                    if (enc_buf.len + take > 8u * 1024u * 1024u) { st = FLY_ERR_IO; break; }
                    st = fly_buf_append(&enc_buf, rbuf, take);
                } else
#endif
                if (eff_chunk != nullptr && take > 0 && eff_chunk(rbuf, take, eff_ctx) != 0) {
                    st = FLY_ERR_ABORTED;
                    break;
                }
                total += take;
            }
        }
#ifdef FLY_HAVE_MINIZ
        if (st == FLY_OK && use_inflate && enc_buf.len > 0) {
            const uint8_t *in_p = (const uint8_t *)enc_buf.data;
            size_t in_len = enc_buf.len;
            int wbits = -MZ_DEFAULT_WINDOW_BITS; /* raw deflate / gzip payload */
            if (resp.content_encoding == 1) {
                /* Skip RFC 1952 gzip header. */
                if (in_len >= 10 && in_p[0] == 0x1F && in_p[1] == 0x8B && in_p[2] == 8) {
                    uint8_t flg = in_p[3];
                    size_t off = 10;
                    if (flg & 0x04u) {
                        if (off + 2 > in_len) st = FLY_ERR_PARSE;
                        else { size_t xl = (size_t)in_p[off] | ((size_t)in_p[off + 1] << 8); off += 2 + xl; }
                    }
                    if (st == FLY_OK && (flg & 0x08u)) { while (off < in_len && in_p[off] != 0) off++; off++; }
                    if (st == FLY_OK && (flg & 0x10u)) { while (off < in_len && in_p[off] != 0) off++; off++; }
                    if (st == FLY_OK && (flg & 0x02u)) off += 2;
                    if (st == FLY_OK && off < in_len) {
                        in_p += off;
                        in_len = (in_len - off >= 8) ? (in_len - off - 8) : (in_len - off);
                    } else {
                        st = FLY_ERR_PARSE;
                    }
                } else {
                    st = FLY_ERR_PARSE;
                }
            } else {
                wbits = MZ_DEFAULT_WINDOW_BITS; /* zlib-wrapped deflate */
            }
            if (st == FLY_OK) {
                mz_stream zs;
                memset(&zs, 0, sizeof(zs));
                zs.next_in = in_p;
                zs.avail_in = (unsigned int)in_len;
                int zrc = mz_inflateInit2(&zs, wbits);
                if (zrc != MZ_OK && resp.content_encoding == 2) {
                    /* Fallback to raw deflate if server omitted zlib header. */
                    memset(&zs, 0, sizeof(zs));
                    zs.next_in = in_p;
                    zs.avail_in = (unsigned int)in_len;
                    zrc = mz_inflateInit2(&zs, -MZ_DEFAULT_WINDOW_BITS);
                }
                if (zrc == MZ_OK) {
                    uint8_t out_chunk[16384];
                    size_t total_out = 0;
                    for (;;) {
                        zs.next_out = out_chunk;
                        zs.avail_out = sizeof(out_chunk);
                        int r = mz_inflate(&zs, MZ_NO_FLUSH);
                        size_t produced = sizeof(out_chunk) - zs.avail_out;
                        if (produced > 0) {
                            total_out += produced;
                            if (total_out > 32u * 1024u * 1024u) { st = FLY_ERR_IO; break; }
                            if (on_chunk((const char *)out_chunk, produced, cb_ctx) != 0) { st = FLY_ERR_ABORTED; break; }
                        }
                        if (r == MZ_STREAM_END) break;
                        if (r != MZ_OK) { st = FLY_ERR_PARSE; break; }
                    }
                    mz_inflateEnd(&zs);
                } else {
                    st = FLY_ERR_PARSE;
                }
            }
        }
        fly_buf_free(&enc_buf);
#endif
    }

    fly_buf_free(&hdr_buf);
    if (io.tls != nullptr) fly_tls_close(io.tls);
    close(sock_fd);
    return st;
    }
    return FLY_ERR_IO;
}
