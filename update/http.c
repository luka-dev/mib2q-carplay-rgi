/* Single-use phone receiver. No installer, shell, proxy or filesystem routes. */
#if !defined(_POSIX_C_SOURCE) && !defined(_QNX_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include "http.h"

#include <sys/types.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#ifdef __QNXNTO__
/* Use libc's C99 functions. The 6.5 header macros use GNU statements. */
#undef ntohs
#undef ntohl
#endif

enum {
    PEERS = 8, HEADER = 8192, JSON_LIMIT = 1024, CHUNK = 65536,
    MAX_UPLOAD = 16 * 1024 * 1024, MAX_ASSET = 65536, MAX_HISTORY = 65536,
    SESSION_MS = 300000, IO_MS = 8000, UPLOAD_MS = 90000, ABORT_MS = 1000
};

static const struct {
    const char *path, *type;
} web[] = {
    { "/phone.html", "text/html; charset=utf-8" },
    { "/phone.js", "text/javascript; charset=utf-8" },
    { "/messages.js", "text/javascript; charset=utf-8" },
    { "/ui.js", "text/javascript; charset=utf-8" },
    { "/style.css", "text/css; charset=utf-8" }
};
#define ASSETS (sizeof(web) / sizeof(web[0]))

struct asset {
    char *data;
    size_t size;
};

struct peer {
    int fd;
    struct in_addr address;
    enum { HEADERS, PAIR, CANCEL, UPLOAD, RESPONSE } step;
    uint64_t start, last;
    char buffer[HEADER + 1];
    size_t used, length;
    const char *body;
    size_t body_size;
    int terminal;
};

struct http {
    int listener, file, phase, readonly, failures, started, aborted;
    uint16_t port;
    uint64_t start, aborted_at;
    struct in_addr paired;
    char origin[40], pin[7], secret[33], token[65];
    char pairing[128], approval[512], *ready;
    struct asset assets[ASSETS];
    int (*begin)(void *, size_t);
    int (*check_history)(void *);
    void *context;
    size_t total, received;
    struct peer peers[PEERS];
    char chunk[CHUNK];
};

static void drop(int *fd)
{
    if (*fd >= 0) close(*fd);
    *fd = -1;
}

static void stop(struct http *h, struct peer *keep)
{
    size_t i;
    drop(&h->listener);
    drop(&h->file);
    for (i = 0; i < PEERS; ++i)
        if (&h->peers[i] != keep) drop(&h->peers[i].fd);
}

void http_close(struct http *h)
{
    size_t i;
    if (!h) return;
    stop(h, NULL);
    for (i = 0; i < ASSETS; ++i) free(h->assets[i].data);
    free(h->ready);
    free(h);
}

/* Resolve only the fixed, local application assets, before binding. */
static int load_asset(struct asset *a, const char *dir, const char *name)
{
    struct stat before, after;
    char path[1024];
    int n = snprintf(path, sizeof(path), "%s%s", dir, name);
    int flags = O_RDONLY | O_NONBLOCK, fd;
    size_t used = 0;
    if (n < 0 || (size_t)n >= sizeof(path) ||
        lstat(path, &before) || !S_ISREG(before.st_mode)) return -1;
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    fd = open(path, flags);
    if (fd < 0) return -1;
    if (fstat(fd, &after) || !S_ISREG(after.st_mode) ||
        before.st_dev != after.st_dev || before.st_ino != after.st_ino ||
        after.st_size <= 0 || after.st_size > MAX_ASSET) goto fail;
    a->size = (size_t)after.st_size;
    a->data = malloc(a->size);
    if (!a->data) goto fail;
    while (used < a->size) {
        ssize_t got = read(fd, a->data + used, a->size - used);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) goto fail;
        used += (size_t)got;
    }
    return close(fd);
fail:
    close(fd);
    return -1;
}

static int nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL);
    return flags >= 0 && !fcntl(fd, F_SETFL, flags | O_NONBLOCK) &&
           !fcntl(fd, F_SETFD, FD_CLOEXEC);
}

static int local_address(const char *ip, struct in_addr *addr)
{
    uint32_t v;
    if (!ip || inet_pton(AF_INET, ip, addr) != 1) return 0;
    v = ntohl(addr->s_addr);
    /* Only the lab loopback address and RFC 1918 ranges. */
    return v == 0x7f000001U || (v >> 24) == 10 || (v >> 20) == 0xac1 ||
           (v >> 16) == 0xc0a8;
}

static int valid_code(const char *s, size_t size, int hex)
{
    const char *alphabet = hex ? "0123456789abcdefABCDEF" : "0123456789";
    return s && strlen(s) == size && strspn(s, alphabet) == size;
}

static int responses(struct http *h, const char *version, const char *history)
{
    const char *fmt = "{\"phase\":\"%s\",\"code\":\"%s\",\"readonly\":%s,"
                      "\"sample\":false,\"version\":\"%s\",\"limit\":%d,\"history\":%s}";
    const char *ro = history ? "true" : "false";
    size_t i, n = history ? strlen(history) : 0;
    int count;
    if (!version || !*version || strlen(version) > 128) return -1;
    for (i = 0; version[i]; ++i)
        if (version[i] < ' ' || version[i] > '~' ||
            version[i] == '"' || version[i] == '\\') return -1;
    if (history && (n < 2 || n > MAX_HISTORY ||
                    history[0] != '[' || history[n-1] != ']')) return -1;
    h->readonly = history != NULL;
    h->ready = malloc(n + sizeof(h->approval));
    if (!h->ready) return -1;
    count = snprintf(h->ready, n + sizeof(h->approval), fmt, "ready",
                     h->pin, ro, version, MAX_UPLOAD, history ? history : "[]");
    if (count < 0 || (size_t)count >= n + sizeof(h->approval)) return -1;
    snprintf(h->approval, sizeof(h->approval), fmt, "approve",
             h->pin, ro, version, MAX_UPLOAD, "[]");
    snprintf(h->pairing, sizeof(h->pairing), "{\"code\":\"%s\",\"token\":\"%s\"}",
             h->pin, h->token);
    return 0;
}

struct http *http_open(const char *ip, const char *webdir, const char *pin,
                       const char *secret, const char *token, const char *version,
                       const char *history, int (*begin)(void *, size_t), void *context)
{
    struct sockaddr_in addr;
    socklen_t len = sizeof(addr);
    struct http *h;
    size_t i;
    memset(&addr, 0, sizeof(addr));
#if defined(__QNXNTO__) || defined(__APPLE__)
    addr.sin_len = sizeof(addr);
#endif
    addr.sin_family = AF_INET;
    if (!local_address(ip, &addr.sin_addr) || !webdir || !*webdir ||
        !valid_code(pin, 6, 0) || !valid_code(secret, 32, 1) ||
        !valid_code(token, 64, 1) || (!history && !begin)) return NULL;
    h = calloc(1, sizeof(*h));
    if (!h) return NULL;
    h->listener = h->file = -1;
    for (i = 0; i < PEERS; ++i) h->peers[i].fd = -1;
    h->phase = HTTP_PAIRING;
    h->begin = begin;
    h->context = context;
    memcpy(h->pin, pin, sizeof(h->pin));
    memcpy(h->secret, secret, sizeof(h->secret));
    memcpy(h->token, token, sizeof(h->token));
    if (responses(h, version, history)) goto fail;
    for (i = 0; i < ASSETS; ++i)
        if (load_asset(&h->assets[i], webdir, web[i].path)) goto fail;
    h->listener = socket(AF_INET, SOCK_STREAM, 0);
    if (h->listener < 0 || !nonblocking(h->listener) ||
        bind(h->listener, (struct sockaddr *)&addr, sizeof(addr)) ||
        getsockname(h->listener, (struct sockaddr *)&addr, &len) ||
        listen(h->listener, PEERS)) goto fail;
    h->port = ntohs(addr.sin_port);
    snprintf(h->origin, sizeof(h->origin), "http://%s:%u", ip, (unsigned)h->port);
    return h;
fail:
    http_close(h);
    return NULL;
}

uint16_t http_port(const struct http *h) { return h->port; }
size_t http_total(const struct http *h) { return h->total; }
size_t http_received(const struct http *h) { return h->received; }

void http_history_guard(struct http *h, int (*check)(void *))
{
    h->check_history = check;
}

int http_approve(struct http *h)
{
    if (h->phase != HTTP_APPROVE || h->listener < 0) return -1;
    h->phase = HTTP_READY;
    return 0;
}

static void respond(struct peer *p, const char *status, const char *type,
                    const char *body, size_t size)
{
    /* All fields are fixed literals except the bounded payload length. */
    int count = snprintf(p->buffer, sizeof(p->buffer),
        "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %lu\r\n"
        "Connection: close\r\nCache-Control: no-store\r\nReferrer-Policy: same-origin\r\n"
        "X-Content-Type-Options: nosniff\r\nCross-Origin-Resource-Policy: same-origin\r\n"
        "Content-Security-Policy: default-src 'self'; connect-src 'self' https://api.github.com; "
        "frame-ancestors 'none'; form-action 'none'; base-uri 'none'; "
        "style-src 'self' 'unsafe-inline'; img-src 'self' data:; object-src 'none'\r\n\r\n",
        status, type, (unsigned long)size);
    p->length = count > 0 && (size_t)count < sizeof(p->buffer) ? (size_t)count : 0;
    p->used = 0;
    p->body = body;
    p->body_size = size;
    p->step = RESPONSE;
}

static void json(struct peer *p, const char *status, const char *body)
{
    respond(p, status, "application/json", body, strlen(body));
}

static void deny(struct peer *p)
{
    json(p, "403 Forbidden", "{\"error\":\"Unavailable\"}");
}

static void finish(struct http *h, struct peer *p, int phase)
{
    stop(h, p);
    p->terminal = phase;
}

static int matches(const char *candidate, const char *expected)
{
    size_t i, n = strlen(expected);
    volatile unsigned diff = 0;
    if (!candidate || strlen(candidate) != n) return 0;
    for (i = 0; i < n; ++i) diff |= (unsigned char)(candidate[i] ^ expected[i]);
    return diff == 0;
}

/* phone.js submits only {} or {"code":"..."} with ASCII credentials. */
static char *space(char *s)
{
    return s + strspn(s, " \t\r\n");
}

static char *json_code(char *s, int pairing)
{
    char *value, *end;
    s = space(s);
    if (*s != '{') return NULL;
    s = space(s + 1);
    value = s;
    if (pairing) {
        if (strncmp(s, "\"code\"", 6)) return NULL;
        s = space(s + 6);
        if (*s != ':') return NULL;
        s = space(s + 1);
        if (*s != '"') return NULL;
        value = s + 1;
        end = strchr(value, '"');
        if (!end) return NULL;
        *end = '\0';
        s = space(end + 1);
    }
    return *s == '}' && !*space(s + 1) ? value : NULL;
}

static void small_request(struct http *h, struct peer *p)
{
    char *code;
    p->buffer[p->used] = '\0';
    code = memchr(p->buffer, 0, p->used) ? NULL : json_code(p->buffer, p->step == PAIR);
    if (p->step == CANCEL) {
        if (code) {
            json(p, "200 OK", "{}");
            finish(h, p, HTTP_CANCELLED);
        } else deny(p);
    } else if (h->phase != HTTP_PAIRING) {
        deny(p); /* Another connection may have paired during body receipt. */
    } else if (!matches(code, h->pin) && !matches(code, h->secret)) {
        json(p, "403 Forbidden", "{\"error\":\"Invalid code\"}");
        if (++h->failures >= 5) finish(h, p, HTTP_FAILED);
    } else {
        h->paired = p->address;
        h->phase = HTTP_APPROVE;
        json(p, "200 OK", h->pairing);
    }
}

struct request {
    char *path, *host, *origin, *token, *mime, *length;
    int post;
};

static char *trim(char *s)
{
    size_t n;
    s += strspn(s, " \t");
    n = strlen(s);
    while (n && (s[n-1] == ' ' || s[n-1] == '\t')) s[--n] = '\0';
    return s;
}

static int parse_headers(struct request *r, char *s)
{
    char *line, *end;
    static const char keys[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789!#$%&'*+-.^_|~\x60";
    if (!strncmp(s, "GET ", 4)) r->path = s + 4;
    else if (!strncmp(s, "POST ", 5)) {
        r->post = 1;
        r->path = s + 5;
    } else return 0;
    line = strstr(r->path, "\r\n");
    if (!line) return 0;
    *line = '\0';
    end = strchr(r->path, ' ');
    if (!end || strcmp(end, " HTTP/1.1")) return 0;
    *end = '\0';
    for (s = line + 2; *s; s = line + 2) {
        char **slot = NULL;
        line = strstr(s, "\r\n");
        if (!line) return 0;
        *line = '\0';
        end = s + strspn(s, keys);
        if (end == s || *end != ':') return 0;
        *end++ = '\0';
        if (!strcasecmp(s, "Host")) slot = &r->host;
        else if (!strcasecmp(s, "Origin")) slot = &r->origin;
        else if (!strcasecmp(s, "X-Session")) slot = &r->token;
        else if (!strcasecmp(s, "Content-Type")) slot = &r->mime;
        else if (!strcasecmp(s, "Content-Length")) slot = &r->length;
        else if (!strcasecmp(s, "Expect") || !strcasecmp(s, "Transfer-Encoding") ||
                 !strcasecmp(s, "Content-Encoding")) return 0;
        if (slot) {
            if (*slot) return 0;
            *slot = trim(end);
        }
    }
    return 1;
}

static int length_value(const char *s, size_t *value)
{
    size_t n = 0;
    if (!s || !*s || strlen(s) > 8) return 0;
    while (*s) {
        if (*s < '0' || *s > '9') return 0;
        n = n * 10 + (size_t)(*s++ - '0');
    }
    *value = n;
    return 1;
}

static void route(struct http *h, struct peer *p, size_t extra)
{
    struct request r = {0};
    size_t i;
    int authorized;
    if (!parse_headers(&r, p->buffer) || !r.host || strcmp(r.host, h->origin + 7) ||
        (r.post && !r.origin) || (r.origin && strcmp(r.origin, h->origin)) ||
        (r.length && !length_value(r.length, &p->length)) || extra > p->length)
        goto refused;
    authorized = h->phase != HTTP_PAIRING && h->paired.s_addr == p->address.s_addr &&
                 matches(r.token, h->token);
    if (!r.post) {
        if (p->length) goto refused;
        if (!strcmp(r.path, "/")) r.path = "/phone.html";
        for (i = 0; i < ASSETS; ++i) {
            if (strcmp(r.path, web[i].path)) continue;
            respond(p, "200 OK", web[i].type, h->assets[i].data, h->assets[i].size);
            return;
        }
        if (!strcmp(r.path, "/api/state")) {
            if (!authorized || h->phase == HTTP_RECEIVING) goto refused;
            if (h->phase == HTTP_READY && h->readonly && h->check_history &&
                !h->check_history(h->context)) {
                deny(p);
                finish(h, p, HTTP_FAILED);
                return;
            }
            json(p, "200 OK", h->phase == HTTP_READY ? h->ready : h->approval);
            return;
        }
    } else if (!strcmp(r.path, "/api/upload")) {
        struct stat st;
        if (!authorized || h->phase != HTTP_READY || h->readonly ||
            !p->length || p->length > MAX_UPLOAD || !r.mime ||
            strcasecmp(r.mime, "application/octet-stream")) goto refused;
        h->file = h->begin(h->context, p->length);
        if (h->file < 0 || fstat(h->file, &st) || !S_ISREG(st.st_mode) ||
            st.st_size || lseek(h->file, 0, SEEK_CUR) != 0) {
            deny(p);
            finish(h, p, HTTP_FAILED);
            return;
        }
        h->total = p->length;
        h->phase = HTTP_RECEIVING;
        p->step = UPLOAD;
        return;
    } else if (!strcmp(r.path, "/api/pair") || !strcmp(r.path, "/api/cancel")) {
        int pair = !strcmp(r.path, "/api/pair");
        if ((pair ? h->phase != HTTP_PAIRING : !authorized) ||
            !p->length || p->length > JSON_LIMIT || !r.mime ||
            (strcasecmp(r.mime, "application/json") &&
             strcasecmp(r.mime, "application/json; charset=utf-8"))) goto refused;
        p->step = pair ? PAIR : CANCEL;
        return;
    }
    json(p, "404 Not Found", "{\"error\":\"Not found\"}");
    return;
refused:
    deny(p);
}

static void upload(struct http *h, struct peer *p, const char *data, size_t count)
{
    struct stat st;
    int rc;
    if (count > h->total - h->received) goto fail;
    while (count) {
        ssize_t n = write(h->file, data, count);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) goto fail;
        data += n;
        count -= (size_t)n;
        h->received += (size_t)n;
    }
    if (h->received != h->total) return;
    if (fsync(h->file) || fstat(h->file, &st) || st.st_size != (off_t)h->total) goto fail;
    rc = close(h->file);
    h->file = -1;
    if (rc) goto fail;
    json(p, "200 OK", "{\"received\":true}");
    finish(h, p, HTTP_RECEIVED);
    return;
fail:
    deny(p);
    finish(h, p, HTTP_FAILED);
}

/* Parse only the header bytes. A TCP read can include arbitrary binary body
 * data and a delimiter can straddle two reads. */
static void headers(struct http *h, struct peer *p, size_t old)
{
    size_t i, n, extra;
    for (n = old > 3 ? old - 3 : 0; n + 4 <= p->used; ++n)
        if (!memcmp(p->buffer + n, "\r\n\r\n", 4)) break;
    if (n + 4 > p->used) {
        if (p->used == HEADER) deny(p);
        return;
    }
    for (i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)p->buffer[i];
        if (c == '\r' && p->buffer[i+1] == '\n') ++i;
        else if ((c < ' ' && c != '\t') || c >= 127) {
            deny(p);
            return;
        }
    }
    p->buffer[n+2] = '\0';
    extra = p->used - (n + 4);
    route(h, p, extra);
    if (p->step == RESPONSE) return;
    if (p->step == UPLOAD) {
        upload(h, p, p->buffer + n + 4, extra);
        return;
    }
    memmove(p->buffer, p->buffer + n + 4, extra);
    p->used = extra;
    if (p->used == p->length) small_request(h, p);
}

static int retryable(void)
{
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
}

/* Return 1 after the entire response has been queued, 0 to poll again,
 * or -1 on disconnect. Never reuse a connection for another request. */
static int service(struct http *h, struct peer *p, uint64_t now)
{
    if (p->step != RESPONSE) {
        int receiving = p->step == UPLOAD;
        char *buf = receiving ? h->chunk : p->buffer + p->used;
        size_t size = receiving ? CHUNK : HEADER - p->used;
        ssize_t n = recv(p->fd, buf, size, 0);
        if (n < 0 && retryable()) return 0;
        if (n <= 0) return -1;
        p->last = now;
        if (receiving) upload(h, p, buf, (size_t)n);
        else {
            size_t old = p->used;
            p->used += (size_t)n;
            if (p->step == HEADERS) headers(h, p, old);
            else if (p->used > p->length) deny(p);
            else if (p->used == p->length) small_request(h, p);
        }
        if (p->step != RESPONSE) return 0;
        p->start = now;
    }
    if (!p->length) return -1;
    while (p->used < p->length + p->body_size) {
        int header = p->used < p->length;
        const char *buf = header ? p->buffer : p->body;
        size_t size = header ? p->length : p->body_size;
        size_t offset = header ? p->used : p->used - p->length;
        ssize_t n = send(p->fd, buf + offset, size - offset, 0);
        if (n < 0 && retryable()) return 0;
        if (n <= 0) return -1;
        p->used += (size_t)n;
        p->last = now;
    }
    return 1;
}

static int accept_peers(struct http *h, uint64_t now)
{
    size_t i;
    for (i = 0; i < PEERS; ++i) {
        struct peer *p = &h->peers[i];
        struct sockaddr_in addr;
        socklen_t len = sizeof(addr);
        int fd;
        if (p->fd >= 0) continue;
        fd = accept(h->listener, (struct sockaddr *)&addr, &len);
        if (fd < 0) return retryable() || errno == ECONNABORTED ? 0 : -1;
        if (!nonblocking(fd)) {
            close(fd);
            return -1;
        }
        memset(p, 0, sizeof(*p));
        p->fd = fd;
        p->address = addr.sin_addr;
        p->start = p->last = now;
        p->step = HEADERS;
    }
    return 0;
}

int http_poll(struct http *h, uint64_t now)
{
    size_t i;
    if (h->phase >= HTTP_RECEIVED) return h->phase;
    if (!h->started) {
        h->start = now;
        h->started = 1;
    }
    if (now - h->start >= SESSION_MS ||
        (h->aborted && now - h->aborted_at >= ABORT_MS) ||
        (h->listener >= 0 && accept_peers(h, now))) goto fail;
    for (i = 0; i < PEERS; ++i) {
        struct peer *p = &h->peers[i];
        int rc;
        if (p->fd < 0) continue;
        if (now - p->last >= IO_MS ||
            now - p->start >= (p->step == UPLOAD ? UPLOAD_MS : IO_MS)) {
            if (p->step == UPLOAD || p->terminal) goto fail;
            drop(&p->fd);
            continue;
        }
        rc = service(h, p, now);
        if (!rc) continue;
        drop(&p->fd);
        if (p->terminal) {
            if (rc < 0 && p->terminal == HTTP_RECEIVED) goto fail;
            h->phase = p->terminal;
            return h->phase;
        }
        if (p->step == UPLOAD) {
            /* phone.js aborts the XHR before posting cancel. Drop the
             * partial file now but allow that second request to arrive. */
            drop(&h->file);
            h->aborted = 1;
            h->aborted_at = now;
        }
    }
    return h->phase;
fail:
    stop(h, NULL);
    h->phase = HTTP_FAILED;
    return h->phase;
}
