#include "manager.h"
#include "transaction.h"
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static volatile sig_atomic_t stopping;
static void stop(int sig) { (void)sig; stopping = 1; }

static int nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL);
    return flags == -1 ? -1 : fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

/* One short request per connection. Never let a stalled menu stop HTTP,
 * volume monitoring or expiry. Unauthenticated loopback is bench-only. */
struct peer {
    int fd, used, size, sent;
    uint64_t deadline;
    char line[128], reply[8192];
};

static int process(struct manager *m, struct peer *p)
{
    ssize_t n;
    if (clock_ms() >= p->deadline) return -1;
    if (!p->size) {
        n = recv(p->fd, p->line+p->used, sizeof(p->line)-p->used, 0);
        if (!n) return -1;
        if (n > 0) {
            int end = p->used + (int)n;
            while (p->used < end) {
                unsigned char ch = (unsigned char)p->line[p->used++];
                if (ch == '\n' && p->used == end) {
                    p->line[end-1] = 0;
                    p->size = manager_request(m, p->line, p->reply, sizeof(p->reply));
                    /* File I/O is outside the allowance for socket reads. */
                    p->deadline = clock_ms()+2000;
                    return p->size > 0 ? 0 : -1;
                }
                if (ch < 32 || ch > 126) return -1;
            }
            return p->used == sizeof(p->line) ? -1 : 0;
        }
    } else {
        n = send(p->fd, p->reply+p->sent, (size_t)(p->size-p->sent), 0);
        if (n >= 0) {
            p->sent += (int)n;
            return !n || p->sent == p->size ? -1 : 0;
        }
    }
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? 0 : -1;
}

int serve(const struct settings *s)
{
    struct sockaddr_in addr;
    socklen_t len = sizeof(addr);
    struct manager *m;
    struct peer p;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    int reuse = 1;
    if (fd < 0) return 1;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((unsigned short)s->port);
    if (nonblocking(fd) || setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) ||
        bind(fd, (struct sockaddr *)&addr, sizeof(addr)) ||
        listen(fd, 4) || getsockname(fd, (struct sockaddr *)&addr, &len) ||
        !(m = manager_start(s))) { close(fd); return 1; }
    printf("PORT=%u\n", (unsigned)ntohs(addr.sin_port));
    fflush(stdout);
    p.fd = -1;
    while (!stopping) {
        struct pollfd watch;
        int rc;
        watch.fd = p.fd < 0 ? fd : p.fd;
        watch.events = p.fd >= 0 && p.size ? POLLOUT : POLLIN;
        watch.revents = 0;
        rc = poll(&watch, 1, 10);
        if (rc < 0 && errno != EINTR) break;
        manager_tick(m);
        if (stopping) break;
        if (p.fd >= 0) {
            if (process(m, &p)) { close(p.fd); p.fd = -1; }
        } else if (rc > 0) {
            p.fd = accept(fd, NULL, NULL);
            if (p.fd < 0) continue;
            if (nonblocking(p.fd)) { close(p.fd); p.fd = -1; continue; }
            p.used = p.size = p.sent = 0;
            p.deadline = clock_ms()+2000;
        }
    }
    if (p.fd >= 0) close(p.fd);
    close(fd);
    manager_stop(m);
    return stopping ? 0 : 1;
}

int main(int argc, char **argv)
{
    struct settings s;
    int skip = configure(&s, argc, argv);
    if (skip < 0) return 2;
    argc -= skip;
    argv += skip;
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, stop);
    signal(SIGINT, stop);
    if (argc == 2 && !strcmp(argv[1], "serve")) return serve(&s);
#ifndef UPDATE_PROBE
    if (argc == 3 && !strcmp(argv[1], "init"))
        return tx_init(s.dir, "atlas-1", argv[2]) ? 1 : 0;
    if (argc == 3 && !strcmp(argv[1], "ack")) {
        struct tx_state before;
        return tx_open(s.dir, &before) || before.phase != TX_RESTART ||
               strcmp(argv[2], before.hash) || tx_boot(s.dir, &before);
    }
#endif
    return 2;
}
