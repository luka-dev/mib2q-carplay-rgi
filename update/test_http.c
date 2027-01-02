/* Host tests. Actual TCP, assets and unlinked temporary files. The caller
 * supplies a deterministic monotonic clock and the local approval action. */
#define _POSIX_C_SOURCE 200809L
#include "http.h"

#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define IP "127.0.0.1"
#define PIN "012345"
#define SECRET "0123456789abcdef0123456789abcdef"
#define TOKEN SECRET SECRET
#define AUTH "X-Session: " TOKEN "\r\n"
#define JSON "Content-Type: application/json\r\n"
#define BIN "Content-Type: application/octet-stream\r\n"
#define LIMIT (16U * 1024 * 1024)

static struct http *h;
static const char *dir;
static uint64_t now;
static FILE *file;
static int calls, borrowed, refusal;
static size_t requested;
static uint16_t port;

static int begin(void *ctx, size_t size)
{
    assert(ctx == &calls);
    ++calls;
    requested = size;
    if (refusal == 1) return -1;
    if (refusal == 2) { /* Valid initial size and offset, write must fail. */
        char path[1024];
        const char *tmp = getenv("TMPDIR");
        int fd;
        snprintf(path, sizeof(path), "%s/http-test.XXXXXX", tmp ? tmp : "/tmp");
        fd = mkstemp(path);
        assert(fd >= 0);
        borrowed = open(path, O_RDONLY);
        assert(borrowed >= 0 && !unlink(path));
        close(fd);
        return borrowed;
    }
    assert(!file);
    file = tmpfile();
    assert(file);
    borrowed = dup(fileno(file));
    assert(borrowed >= 0);
    return borrowed;
}

static int tick(void) { return http_poll(h, now); }

static void start(const char *history)
{
    calls = refusal = 0;
    requested = now = 0;
    borrowed = -1;
    h = http_open(IP, dir, PIN, SECRET, TOKEN, "test-1", history, begin, &calls);
    if (!h) perror("http_open");
    assert(h && tick() == HTTP_PAIRING && http_approve(h) < 0);
    port = http_port(h);
    assert(port);
}

static int client(int open)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0), rc;
    struct sockaddr_in addr;
    assert(fd >= 0);
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    assert(inet_pton(AF_INET, IP, &addr.sin_addr) == 1);
    addr.sin_port = htons(port);
    rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    if (open) {
        assert(!rc);
        assert(!fcntl(fd, F_SETFL, O_NONBLOCK));
    } else assert(rc < 0);
    return fd;
}

static void end(int phase)
{
    if (phase >= HTTP_RECEIVED) {
        assert(tick() == phase);
        close(client(0));
    }
    http_close(h);
    h = NULL;
    if (borrowed >= 0) assert(fcntl(borrowed, F_GETFD) < 0 && errno == EBADF);
    if (file) {
        fclose(file);
        file = NULL;
    }
    close(client(0));
}

static int again(void)
{
    return errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK;
}

static void push(int fd, const char *data, size_t n)
{
    while (n) {
        ssize_t sent = send(fd, data, n, 0);
        if (sent < 0 && again()) {
            tick();
            continue;
        }
        assert(sent > 0);
        tick();
        data += sent;
        n -= (size_t)sent;
    }
}

static const char *answer(int fd, int status)
{
    static char buf[68000];
    size_t used = 0;
    char *body, *length;
    for (;;) {
        ssize_t n;
        tick();
        assert(used < sizeof(buf)-1);
        n = recv(fd, buf + used, sizeof(buf)-1-used, 0);
        if (n < 0 && again()) continue;
        assert(n >= 0);
        if (!n) break;
        used += (size_t)n;
    }
    close(fd);
    buf[used] = '\0';
    assert(!strncmp(buf, "HTTP/1.1 ", 9) && atoi(buf+9) == status);
    assert(strstr(buf, "Cache-Control: no-store\r\n"));
    assert(strstr(buf, "Connection: close\r\n"));
    assert(strstr(buf, "frame-ancestors 'none'"));
    assert(!strstr(buf, "Access-Control-Allow-Origin"));
    length = strstr(buf, "Content-Length: ");
    body = strstr(buf, "\r\n\r\n");
    assert(body && length);
    body += 4;
    assert(strtoul(length + 16, NULL, 10) == used - (size_t)(body - buf));
    return body;
}

static int request(const char *method, const char *path, const char *headers,
                   const char *body, int origin)
{
    char message[12000], from[64];
    int fd = client(1), n;
    snprintf(from, sizeof(from), "Origin: http://" IP ":%u\r\n", (unsigned)port);
    n = snprintf(message, sizeof(message), "%s %s HTTP/1.1\r\nHost: " IP ":%u\r\n%s%s\r\n%s",
                 method, path, (unsigned)port, origin ? from : "", headers, body);
    assert(n > 0 && (size_t)n < sizeof(message));
    push(fd, message, (size_t)n);
    return fd;
}

static const char *get(const char *path, const char *headers, int status)
{
    return answer(request("GET", path, headers, "", 0), status);
}

static const char *post(const char *path, const char *headers, const char *body, int status)
{
    char all[512];
    snprintf(all, sizeof(all), "%sContent-Length: %lu\r\n", headers, (unsigned long)strlen(body));
    return answer(request("POST", path, all, body, 1), status);
}

static void approve(void)
{
    const char *data = post("/api/pair", JSON, "{\"code\":\"" PIN "\"}", 200);
    assert(strstr(data, TOKEN) && tick() == HTTP_APPROVE);
    assert(!http_approve(h) && tick() == HTTP_READY && http_approve(h) < 0);
}

static void assets(void)
{
    const char *paths[] = { "/", "/phone.html", "/phone.js", "/ui.js", "/messages.js", "/style.css" };
    const char *unknown[] = { "/../http.c", "/mmi.html", "/mmi.js", "/api/sample",
                              "/api/state?x", "/api/command", "//phone.html", "/%2e/" };
    int peers[6];
    size_t i;
    assert(!http_open("0.0.0.0", dir, PIN, SECRET, TOKEN, "test", NULL, begin, NULL));
    assert(!http_open(IP, dir, "11", SECRET, TOKEN, "test", NULL, begin, NULL));
    assert(!http_open(IP, dir, PIN, SECRET, TOKEN, "test", NULL, NULL, NULL));
    assert(!http_open(IP, dir, PIN, SECRET, TOKEN, "\"", "[]", NULL, NULL));
    assert(!http_open(IP, "/missing", PIN, SECRET, TOKEN, "test", "[]", NULL, NULL));
    start(NULL);
    for (i = 0; i < 6; ++i) peers[i] = request("GET", paths[i], "", "", 0);
    for (i = 0; i < 6; ++i) {
        char path[1024], content[65536];
        FILE *f;
        const char *r = answer(peers[i], 200);
        snprintf(path, sizeof(path), "%s%s", dir, i ? paths[i] : paths[1]);
        f = fopen(path, "rb");
        assert(f && fread(content, 1, sizeof(content), f) == strlen(r));
        assert(!memcmp(content, r, strlen(r)));
        fclose(f);
    }
    for (i = 0; i < sizeof(unknown)/sizeof(unknown[0]); ++i) get(unknown[i], "", 404);
    post("/api/command", JSON AUTH, "{\"command\":\"INSTALL\"}", 404);
    get("/api/state", AUTH, 403);
    end(HTTP_PAIRING);
}

static void pairing(void)
{
    const char *body = "{\"code\":\"" SECRET "\"}";
    int first, second, i;
    const char *r;
    start(NULL);
    for (i = 1; i <= 5; ++i) {
        r = post("/api/pair", JSON, "{\"code\":\"999999\"}", 403);
        assert(strstr(r, "Invalid code") && !strstr(r, TOKEN));
        assert(tick() == (i < 5 ? HTTP_PAIRING : HTTP_FAILED));
    }
    end(HTTP_FAILED);

    start(NULL);
    post("/api/pair", JSON, "{\"code\":\"" PIN "\",\"x\":\"\"}", 403);
    first = request("POST", "/api/pair", JSON "Content-Length: 43\r\n", "{", 1);
    second = request("POST", "/api/pair", JSON "Content-Length: 43\r\n", "{", 1);
    assert(strlen(body) == 43);
    for (i = 1; i < 43; ++i) push(first, body + i, 1);
    r = answer(first, 200);
    assert(strstr(r, TOKEN) && strstr(r, PIN));
    push(second, body+1, 42);
    assert(!strstr(answer(second, 403), TOKEN));
    assert(!strstr(get("/api/state", AUTH, 200), TOKEN));
    assert(strstr(get("/api/state", AUTH, 200), "\"phase\":\"approve\""));
    post("/api/upload", BIN AUTH, "x", 403);
    post("/api/cancel", JSON, "{}", 403);
    assert(!calls && tick() == HTTP_APPROVE);
    post("/api/cancel", JSON AUTH, "{}", 200);
    end(HTTP_CANCELLED);
}

static void rejected(void)
{
    const char *bad_hosts[] = { "", "Host: example.invalid\r\n", "Host : x\r\n" };
    const char *bad[] = {
        "", "Content-Length: +1", "Content-Length: 0", "Content-Length: 1,1",
        "Content-Length: 16777217", "Content-Length: 4294967297", "Content-Length: 1a",
        "Content-Length: 1\r\ncOntent-length: 1",
        "Content-Length: 1\r\nHost: localhost", "Content-Length: 1\r\nOrigin: null",
        "Content-Length: 1\r\nTransfer-Encoding: chunked", "Content-Length: 1\r\nExpect: nonsense",
        "Content-Length: 1\r\nX-Session: stale", "Content-Length: 1\r\nContent-Type: text/plain",
        "Content-Length: 1\r\n X-Session: stale", "Content-Length: 1\r\nx: abc\nx: 2"
    };
    char headers[9000];
    size_t i;
    start(NULL);
    approve();
    for (i = 0; i < sizeof(bad_hosts)/sizeof(bad_hosts[0]); ++i) {
        int fd = client(1);
        snprintf(headers, sizeof(headers), "GET / HTTP/1.1\r\n%s\r\n", bad_hosts[i]);
        push(fd, headers, strlen(headers));
        answer(fd, 403);
    }
    {
        int fd = client(1);
        memset(headers, 'x', 8192);
        push(fd, headers, 8192);
        answer(fd, 403);
        fd = client(1);
        snprintf(headers, sizeof(headers), "GET / HTTP/1.1\r\nHost: " IP ":%u\r\n\r\n",
                 (unsigned)port);
        for (i = 0; i < strlen(headers); ++i) push(fd, headers + i, 1);
        answer(fd, 200);
    }
    for (i = 0; i < sizeof(bad)/sizeof(bad[0]); ++i) {
        snprintf(headers, sizeof(headers), BIN AUTH "%s\r\n", bad[i]);
        answer(request("POST", "/api/upload", headers, "x", 1), 403);
    }
    get("/api/state", "Origin: null\r\n" AUTH, 403);
    get("/api/state", AUTH "Content-Length: 1\r\n", 403);
    get("/api/state", "", 403);
    get("/api/state", "X-Session: " SECRET "\r\n", 403);
    post("/api/upload", BIN, "x", 403);
    post("/api/upload", AUTH JSON, "x", 403);
    post("/api/cancel", AUTH JSON, "{\"cmd\":\"foo\"}", 403);
    answer(request("POST", "/api/upload", AUTH BIN "Content-Length: 1\r\n", "x", 0), 403);
    answer(request("POST", "/api/cancel", AUTH JSON "Content-Length: 1025\r\n", "", 1), 403);
    assert(!calls && tick() == HTTP_READY);
    end(HTTP_READY);
}

static void history(void)
{
    char history[] = "[\"example result\"]";
    const char *r;
    start(history);
    history[2] = 'Z';
    post("/api/pair", JSON, "{\"code\": \"" PIN "\"}", 200);
    assert(!strstr(get("/api/state", AUTH, 200), "example result"));
    assert(!http_approve(h));
    r = get("/api/state", AUTH, 200);
    assert(strstr(r, "example result") && strstr(r, "\"readonly\":true"));
    post("/api/upload", AUTH BIN, "x", 403);
    assert(!calls);
    post("/api/cancel", AUTH JSON, "{}", 200);
    end(HTTP_CANCELLED);
}

static void transfer(void)
{
    char data[16384], copy[sizeof(data)];
    unsigned i;
    const char *r;
    int fd;
    start(NULL);
    approve();
    r = get("/api/state", AUTH, 200);
    assert(strstr(r, "\"phase\":\"ready\"") && strstr(r, "\"readonly\":false"));
    assert(strstr(r, "\"sample\":false") && strstr(r, "\"limit\":16777216"));
    fd = request("POST", "/api/upload", BIN AUTH "Content-Length: 16777216\r\n", "", 1);
    while (!calls) tick();
    assert(requested == LIMIT && http_total(h) == LIMIT && !http_received(h));
    post("/api/upload", AUTH BIN, "second", 403);
    assert(calls == 1 && tick() == HTTP_RECEIVING);
    for (i = 0; i < sizeof(data); ++i) data[i] = (char)i;
    for (i = 0; i < LIMIT / sizeof(data); ++i) {
        push(fd, data, sizeof(data));
        now += 10;
    }
    assert(!strcmp(answer(fd, 200), "{\"received\":true}"));
    assert(tick() == HTTP_RECEIVED && http_received(h) == LIMIT);
    rewind(file);
    for (i = 0; i < LIMIT / sizeof(data); ++i) {
        assert(fread(copy, 1, sizeof(copy), file) == sizeof(copy));
        assert(!memcmp(copy, data, sizeof(data)));
    }
    assert(fgetc(file) == EOF && !ferror(file));
    end(HTTP_RECEIVED);

    start(NULL);
    approve();
    post("/api/upload", AUTH BIN, "x", 200);
    assert(http_received(h) == 1 && requested == 1);
    end(HTTP_RECEIVED);

    for (i = 1; i <= 2; ++i) {
        start(NULL);
        approve();
        refusal = (int)i;
        post("/api/upload", AUTH BIN, "x", 403);
        assert(calls == 1 && !http_received(h));
        end(HTTP_FAILED);
    }
}

static int partial(void)
{
    int fd;
    start(NULL);
    approve();
    fd = request("POST", "/api/upload", AUTH BIN "Content-Length: 10\r\n", "x", 1);
    while (!http_received(h)) tick();
    assert(http_received(h) == 1 && tick() == HTTP_RECEIVING);
    return fd;
}

static void interruption(void)
{
    int fd, busy;
    char c;
    fd = partial();
    busy = client(1);
    push(busy, "GET /", 5);
    post("/api/cancel", AUTH JSON, "{}", 200);
    end(HTTP_CANCELLED);
    assert(recv(fd, &c, 1, 0) <= 0);
    close(fd);
    close(busy);

    fd = partial();
    close(fd);
    while (fcntl(borrowed, F_GETFD) >= 0) tick();
    post("/api/cancel", AUTH JSON, "{}", 200);
    end(HTTP_CANCELLED);

    fd = partial();
    close(fd);
    while (fcntl(borrowed, F_GETFD) >= 0) tick();
    now += 1000;
    end(HTTP_FAILED);

    fd = partial();
    now += 8000;
    assert(tick() == HTTP_FAILED);
    assert(fcntl(borrowed, F_GETFD) < 0 && errno == EBADF);
    end(HTTP_FAILED);
    close(fd);

    fd = partial();
    assert(!ftruncate(fileno(file), 64));
    push(fd, "123456789", 9);
    answer(fd, 403);
    end(HTTP_FAILED);

    start(NULL);
    approve();
    fd = request("POST", "/api/upload", AUTH BIN "Content-Length: 100\r\n", "x", 1);
    while (!http_received(h)) tick();
    for (now = 6000; now < 90000; now += 6000) {
        size_t before = http_received(h);
        push(fd, "y", 1);
        while (http_received(h) == before) assert(tick() == HTTP_RECEIVING);
    }
    end(HTTP_FAILED);
    close(fd);

    fd = partial();
    end(HTTP_RECEIVING); /* Local Back */
    close(fd);

    start(NULL);
    fd = client(1);
    push(fd, "GET /", 5);
    now = 8000;
    assert(tick() == HTTP_PAIRING);
    close(fd);
    approve();
    now = 299999;
    assert(tick() == HTTP_READY);
    now = 300000;
    end(HTTP_FAILED);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    dir = argv[1];
    signal(SIGPIPE, SIG_IGN);
    alarm(30);
    assets();
    pairing();
    rejected();
    history();
    transfer();
    interruption();
    puts("HTTP PASS: assets, pairing, limits, read-only, binary transfer, cancellation and expiry");
    return 0;
}
