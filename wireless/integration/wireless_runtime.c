/* Own mDNS lifetime around the existing DIO generation supervisor or SI bootstrap.
 * All waits are bounded, including QNX io-pkt MsgSend calls via fork-without-exec
 * probe workers. External responders discovered through IPC are never killed;
 * responder retirement verifies live peer identity fail-closed and uses SIGKILL
 * whenever ownership is ambiguous or detached so stock udsserver_exit cannot
 * blindly unlink a replacement listener's socket.
 * No PID file is treated as authority; only unreaped direct children are signalled.
 */
#ifdef __QNXNTO__
#ifndef _QNX_SOURCE
#define _QNX_SOURCE
#endif
#else
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#endif
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if defined(__QNXNTO__) && !defined(LOCAL_PEEREID)
#error "QNX build requires LOCAL_PEEREID from <sys/un.h>"
#endif

#ifndef MAP_ANON
#define MAP_ANON MAP_ANONYMOUS
#endif

static volatile sig_atomic_t stopping;
static void stop_signal(int n) { (void)n; stopping = 1; }
static uint64_t now_ms(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) return 0;
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}
static int remaining_ms(uint64_t end)
{
    uint64_t now = now_ms();
    if (!now || now >= end) return 0;
    uint64_t diff = end - now;
    return diff > 60000 ? 60000 : (int)diff;
}
static const char *value(const char *key, const char *fallback)
{
    const char *s = getenv(key);
    return s && *s ? s : fallback;
}
/* Prefer QNX4 in-RAM /ramdisk/var/run (supports fcntl F_SETLK/F_GETLK without
 * holding open O_RDWR descriptors on flash /mnt/persist during shutdown). */
static const char *default_lock_path(const char *key, const char *ramdisk_path, const char *persist_path)
{
    const char *s = getenv(key);
    if (s && *s) return s;
    return access("/ramdisk/var/run", W_OK) == 0 ? ramdisk_path : persist_path;
}
static int number(const char *key, int fallback, int minimum, int maximum)
{
    const char *s = getenv(key); char *end;
    if (!s || !*s) return fallback;
    long n = strtol(s, &end, 10);
    return *end || n < minimum || n > maximum ? fallback : (int)n;
}
static int number_clamped(const char *key, int fallback, int parse_min, int clamp_min, int maximum)
{
    const char *s = getenv(key); char *end;
    if (!s || !*s) return fallback;
    long n = strtol(s, &end, 10);
    if (*end || n < parse_min || n > maximum) return fallback;
    return (int)(n < clamp_min ? clamp_min : n);
}
static int reaped_ex(pid_t *pid, int *status, int *status_valid)
{
    if (status_valid) *status_valid = 0;
    if (*pid <= 0) return 1;
    pid_t got = waitpid(*pid, status, WNOHANG);
    if (got == *pid) {
        *pid = -1;
        if (status_valid) *status_valid = 1;
        return 1;
    }
    if (got < 0 && errno == ECHILD) { *pid = -1; return 1; }
    return 0;
}
static int reaped(pid_t *pid, int *status)
{
    return reaped_ex(pid, status, NULL);
}
static int wait_child_ex(pid_t *pid, int milliseconds, int *status, int *status_valid, int interruptible)
{
    uint64_t start = now_ms();
    if (!start) return -1;
    uint64_t end = start + (unsigned)milliseconds;
    for (;;) {
        if (reaped_ex(pid, status, status_valid)) return 0;
        if (interruptible && stopping) return -1;
        int rem = remaining_ms(end);
        if (rem <= 0) break;
        (void)poll(NULL, 0, rem < 20 ? rem : 20);
    }
    return reaped_ex(pid, status, status_valid) ? 0 : -1;
}
static int wait_child(pid_t *pid, int milliseconds, int *status)
{
    return wait_child_ex(pid, milliseconds, status, NULL, 0);
}
static int stop_child(pid_t *pid, int grace, int force)
{
    int status = 0;
    if (reaped(pid, &status)) return 0;
    (void)kill(*pid, SIGTERM);
    if (!wait_child(pid, grace, &status)) return 0;
    if (!force) return -1;
    (void)kill(*pid, SIGKILL);
    return wait_child(pid, 500, &status);
}
/* Retire a detached/ambiguous mdnsd child without running its SIGTERM handler
 * (stock MU1316 udsserver_exit unconditionally unlinks /var/run/mdnsd/mdnsd
 * even when another listener has taken over that pathname). */
static int stop_child_kill_only(pid_t *pid)
{
    int status = 0;
    if (reaped(pid, &status)) return 0;
    (void)kill(*pid, SIGKILL);
    return wait_child(pid, 500, &status);
}
static pid_t launch(const char *path, int responder)
{
    pid_t pid = fork();
    if (!pid) {
        struct sigaction action;
        memset(&action, 0, sizeof(action)); action.sa_handler = SIG_DFL;
        sigemptyset(&action.sa_mask);
        sigaction(SIGTERM, &action, NULL); sigaction(SIGINT, &action, NULL);
        sigaction(SIGHUP, &action, NULL); sigaction(SIGPIPE, &action, NULL);
        sigaction(SIGCHLD, &action, NULL);
        if (responder) {
            const char *preload = getenv("CP_MDNS_PRELOAD");
            if (preload && *preload) setenv("LD_PRELOAD", preload, 1);
            else unsetenv("LD_PRELOAD");
            execl(path, path, "-f", (char *)NULL);
        } else {
            unsetenv("LD_PRELOAD");
            execl(path, path, (char *)NULL);
        }
        _exit(127);
    }
    return pid;
}

static const char *mdns_uds_path(void)
{
    const char *path = getenv("DNSSD_UDS_PATH");
    struct sockaddr_un addr;
    if (!path || !*path || strlen(path) >= sizeof(addr.sun_path))
        return "/var/run/mdnsd/mdnsd";
    return path;
}
static void fill_sockaddr_un(struct sockaddr_un *addr, const char *path)
{
    memset(addr, 0, sizeof(*addr));
    addr->sun_family = AF_UNIX;
#ifdef __QNXNTO__
    addr->sun_len = (unsigned char)sizeof(*addr);
#endif
    size_t len = strlen(path);
    memcpy(addr->sun_path, path, len + 1);
}
static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |  (uint32_t)p[3];
}
struct probe_result {
    int done;
    int stage; /* 0 = pre-connect (lstat/socket), 1 = connect/IPC reached */
    int rc;
    int worker_unavail;
    int conn_refused;
    int transport_drop;
    int stat_ok;
    int stat_same;
    int post_stat_err;
    dev_t dev;
    ino_t ino;
    int has_peer_pid;
    pid_t peer_pid;
};
static int uds_error_rc(const char *path, struct probe_result *res)
{
    struct stat st;
    if (lstat(path, &st) != 0 && errno == ENOENT) return 2;
    if (res) res->transport_drop = 1;
    return 1;
}
static int uds_poll_wait(int fd, short events, uint64_t end, const char *path, struct probe_result *res)
{
    for (;;) {
        int rem = remaining_ms(end);
        if (rem <= 0) return 124;
        struct pollfd pfd;
        pfd.fd = fd; pfd.events = events; pfd.revents = 0;
        int r = poll(&pfd, 1, rem);
        if (r > 0) return 0;
        if (r == 0) return 124;
        if (errno == EINTR) continue;
        if (errno == EAGAIN) {
            int rem2 = remaining_ms(end);
            if (rem2 <= 0) return 124;
            (void)poll(NULL, 0, rem2 < 20 ? rem2 : 20);
            continue;
        }
        return uds_error_rc(path, res);
    }
}
static int uds_connect_bounded(int fd, const char *path, uint64_t end, int *conn_refused)
{
    if (conn_refused) *conn_refused = 0;
    struct sockaddr_un addr;
    fill_sockaddr_un(&addr, path);
    for (;;) {
        if (remaining_ms(end) <= 0) return 124;
        if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) return 0;
        int err = errno;
        if (err == EISCONN) return 0;
        if (err == EINTR) continue;
        if (err == EAGAIN || err == EWOULDBLOCK) {
            int rem = remaining_ms(end);
            if (rem <= 0) return 124;
            (void)poll(NULL, 0, rem < 20 ? rem : 20);
            continue;
        }
        if (err == EINPROGRESS || err == EALREADY) {
            int rc = uds_poll_wait(fd, POLLOUT, end, path, NULL);
            if (rc != 0) return rc;
            int so_err = 0;
            socklen_t so_len = sizeof(so_err);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &so_len) != 0) return 1;
            if (so_err == 0 || so_err == EISCONN) return 0;
            if (so_err == ECONNREFUSED && conn_refused) *conn_refused = 1;
            return so_err == ENOENT ? 2 : 1;
        }
        if (err == ECONNREFUSED && conn_refused) *conn_refused = 1;
        return err == ENOENT ? 2 : 1;
    }
}
static int uds_write_all(int fd, const uint8_t *buf, size_t len, uint64_t end,
                         const char *path, struct probe_result *res)
{
    size_t sent = 0;
    while (sent < len) {
        if (remaining_ms(end) <= 0) return 124;
        ssize_t n = write(fd, buf + sent, len - sent);
        if (n > 0) { sent += (size_t)n; continue; }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            int rc = uds_poll_wait(fd, POLLOUT, end, path, res);
            if (rc != 0) return rc;
            continue;
        }
        return uds_error_rc(path, res);
    }
    return 0;
}
static int uds_read_all(int fd, uint8_t *buf, size_t len, uint64_t end,
                        const char *path, struct probe_result *res)
{
    size_t got = 0;
    while (got < len) {
        int rc = uds_poll_wait(fd, POLLIN, end, path, res);
        if (rc != 0) return rc;
        ssize_t n = read(fd, buf + got, len - got);
        if (n > 0) { got += (size_t)n; continue; }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        return uds_error_rc(path, res);
    }
    return 0;
}
static void uds_read_peer_pid(int fd, struct probe_result *res)
{
#ifdef __QNXNTO__
    struct unpcbid cred;
    socklen_t len = sizeof(cred);
    memset(&cred, 0, sizeof(cred));
    if (getsockopt(fd, 0, LOCAL_PEEREID, &cred, &len) == 0 &&
        len >= (socklen_t)sizeof(cred.unp_pid) && cred.unp_pid > 0) {
        res->has_peer_pid = 1;
        res->peer_pid = cred.unp_pid;
    }
#elif defined(SO_PEERCRED)
    struct ucred cred;
    socklen_t len = sizeof(cred);
    memset(&cred, 0, sizeof(cred));
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0 &&
        len >= (socklen_t)sizeof(cred.pid) && cred.pid > 0) {
        res->has_peer_pid = 1;
        res->peer_pid = cred.pid;
    }
#else
    (void)fd; (void)res;
#endif
}
static void uds_check_post_stat(const char *path, const struct stat *st_before, struct probe_result *res)
{
    struct stat st_after;
    if (lstat(path, &st_after) != 0) {
        if (errno != ENOENT) res->post_stat_err = 1;
        return;
    }
    if (S_ISSOCK(st_after.st_mode) &&
        st_after.st_dev == st_before->st_dev && st_after.st_ino == st_before->st_ino)
        res->stat_same = 1;
}
/* Apple dnssd_ipc DaemonVersion (op=13) probe, verified against MU1316
 * libdns_sd.so.1 and mdnsd. Runs inside a fork-without-exec worker so a wedged
 * QNX io-pkt resource manager can never REPLY-block the supervisor thread. */
static int uds_probe_impl(int timeout_ms, struct probe_result *res, volatile int *stage_out)
{
    static const uint8_t req[42] = {
        0x00, 0x00, 0x00, 0x01, /* version = 1 */
        0x00, 0x00, 0x00, 0x0e, /* datalen = 14 ("DaemonVersion\0") */
        0x00, 0x00, 0x00, 0x00, /* ipc_flags = 0 */
        0x00, 0x00, 0x00, 0x0d, /* op = 13 (getproperty_request) */
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* client_context */
        0x00, 0x00, 0x00, 0x00, /* reg_index = 0 */
        'D', 'a', 'e', 'm', 'o', 'n', 'V', 'e', 'r', 's', 'i', 'o', 'n', '\0'
    };
    const char *path = mdns_uds_path();
    struct stat st_before;
    if (lstat(path, &st_before) != 0) return errno == ENOENT ? 2 : 1;
    if (!S_ISSOCK(st_before.st_mode)) return 1;
    uint64_t start = now_ms();
    if (!start) return 1;
    uint64_t end = start + (unsigned)timeout_ms;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return 1;
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) != 0 ||
        fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) {
        close(fd);
        return 1;
    }
    if (remaining_ms(end) <= 0) { close(fd); return 124; }
    res->stat_ok = 1;
    res->dev = st_before.st_dev;
    res->ino = st_before.st_ino;
    if (stage_out) *stage_out = 1;
    int rc = uds_connect_bounded(fd, path, end, &res->conn_refused);
    if (rc != 0) {
        close(fd);
        uds_check_post_stat(path, &st_before, res);
        return rc;
    }
    /* Capture kernel peer PID right after connect() so stalled/errored probes
     * still distinguish a replacement listener even when QNX/tmpfs reuses ino. */
    uds_read_peer_pid(fd, res);
    rc = uds_write_all(fd, req, sizeof(req), end, path, res);
    if (rc != 0) goto out_fail;
    uint8_t status_buf[4];
    rc = uds_read_all(fd, status_buf, sizeof(status_buf), end, path, res);
    if (rc != 0) goto out_fail;
    /* Any non-zero wire status comes from a live listener (stock mdnsd only
     * returns 0 or -65540 for op=13); never authorize launching a duplicate. */
    if (be32(status_buf) != 0) { rc = 1; goto out_fail; }
    uint8_t len_buf[4];
    rc = uds_read_all(fd, len_buf, sizeof(len_buf), end, path, res);
    if (rc != 0) goto out_fail;
    if (be32(len_buf) != 4) { rc = 1; goto out_fail; }
    uint8_t ver_buf[4];
    rc = uds_read_all(fd, ver_buf, sizeof(ver_buf), end, path, res);
    if (rc != 0) goto out_fail;
    if (be32(ver_buf) == 0) { rc = 1; goto out_fail; }
    if (!res->has_peer_pid) uds_read_peer_pid(fd, res);
    close(fd);
    uds_check_post_stat(path, &st_before, res);
    if (!res->stat_same) {
        /* Path vanished or was swapped mid-reply: never authorize a vanished endpoint. */
        struct stat st_now;
        if (lstat(path, &st_now) != 0 && errno == ENOENT) return 2;
        return 124;
    }
    return 0;
out_fail:
    close(fd);
    uds_check_post_stat(path, &st_before, res);
    return rc;
}
/* Connect-only identity check: obtains kernel peer PID + stable (dev, ino)
 * without waiting for a server reply, so slow/stalled/just-bound owned children
 * are positively identified while foreign replacements (even with reused ino)
 * are caught before any SIGTERM can invoke stock udsserver_exit's blind unlink. */
static int uds_ident_impl(int timeout_ms, struct probe_result *res)
{
    const char *path = mdns_uds_path();
    struct stat st_before;
    if (lstat(path, &st_before) != 0) return errno == ENOENT ? 2 : 3;
    if (!S_ISSOCK(st_before.st_mode)) return 1;
    uint64_t start = now_ms();
    if (!start) return 3;
    uint64_t end = start + (unsigned)timeout_ms;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return 3;
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) != 0 ||
        fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) {
        close(fd);
        return 3;
    }
    res->stat_ok = 1;
    res->dev = st_before.st_dev;
    res->ino = st_before.st_ino;
    int rc = uds_connect_bounded(fd, path, end, &res->conn_refused);
    if (rc == 0) uds_read_peer_pid(fd, res);
    close(fd);
    uds_check_post_stat(path, &st_before, res);
    if (res->post_stat_err) return 3;
    if (rc == 1 && !res->conn_refused) return 3;
    return rc;
}
static int uds_stat_impl(struct probe_result *res)
{
    const char *path = mdns_uds_path();
    struct stat st;
    if (lstat(path, &st) != 0) return errno == ENOENT ? 2 : 1;
    if (!S_ISSOCK(st.st_mode)) return 1;
    res->stat_ok = 1;
    res->dev = st.st_dev;
    res->ino = st.st_ino;
    return 0;
}
/* Returns: 0 = unlinked verified stale socket; 1 = safe skip (absent, live,
 * or replaced by another inode); 3 = inconclusive/unlink failure (preserve
 * ownership for retry or shutdown warning). */
static int uds_cleanup_impl(int timeout_ms, dev_t expect_dev, ino_t expect_ino)
{
    const char *path = mdns_uds_path();
    struct stat cur;
    if (lstat(path, &cur) != 0) return errno == ENOENT ? 1 : 3;
    if (!S_ISSOCK(cur.st_mode) || cur.st_dev != expect_dev || cur.st_ino != expect_ino)
        return 1;
    uint64_t start = now_ms();
    if (!start) return 3;
    uint64_t end = start + (unsigned)timeout_ms;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return 3;
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) != 0 ||
        fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) {
        close(fd);
        return 3;
    }
    int conn_refused = 0;
    int rc = uds_connect_bounded(fd, path, end, &conn_refused);
    close(fd);
    if (rc == 0 || rc == 2) return 1;
    if (rc != 1 || !conn_refused) return 3;
    /* Guard against a late-waking REPLY-blocked worker unlinking after deadline. */
    if (remaining_ms(end) <= 0) return 3;
    if (lstat(path, &cur) != 0) return errno == ENOENT ? 1 : 3;
    if (!S_ISSOCK(cur.st_mode) || cur.st_dev != expect_dev || cur.st_ino != expect_ino)
        return 1;
    if (unlink(path) == 0) return 0;
    return errno == ENOENT ? 1 : 3;
}

enum { UDS_OP_PROBE = 0, UDS_OP_STAT = 1, UDS_OP_CLEANUP = 2, UDS_OP_IDENT = 3 };

struct uds_runner {
    struct probe_result *shm;
    pid_t stuck_worker;
    int lock_fd;
    int prio_fd;
};
static int run_uds_worker(struct uds_runner *runner, int op, int timeout_ms,
                          dev_t expect_dev, ino_t expect_ino, int interruptible,
                          struct probe_result *out)
{
    struct probe_result dummy;
    if (!out) out = &dummy;
    memset(out, 0, sizeof(*out));
    out->rc = 124;
    if (!runner->shm) { out->rc = 1; return 1; }
    int st = 0;
    if (runner->stuck_worker > 0 && !reaped(&runner->stuck_worker, &st)) {
        out->worker_unavail = 1;
        out->rc = 124;
        return 124;
    }
    memset(runner->shm, 0, sizeof(*runner->shm));
    pid_t pid = fork();
    if (pid < 0) {
        out->worker_unavail = 1;
        out->rc = 124;
        return 124;
    }
    if (!pid) {
        /* Drop parent lock descriptors so a wedged worker never pins open
         * O_RDWR descriptors on /mnt/persist or /ramdisk after exit. */
        if (runner->lock_fd >= 0) close(runner->lock_fd);
        if (runner->prio_fd >= 0) close(runner->prio_fd);
        struct sigaction action;
        memset(&action, 0, sizeof(action)); action.sa_handler = SIG_DFL;
        sigemptyset(&action.sa_mask);
        sigaction(SIGTERM, &action, NULL); sigaction(SIGINT, &action, NULL);
        sigaction(SIGHUP, &action, NULL); sigaction(SIGCHLD, &action, NULL);
        struct probe_result local;
        memset(&local, 0, sizeof(local));
        int rc;
        if (op == UDS_OP_PROBE) rc = uds_probe_impl(timeout_ms, &local, &runner->shm->stage);
        else if (op == UDS_OP_STAT) rc = uds_stat_impl(&local);
        else if (op == UDS_OP_IDENT) rc = uds_ident_impl(timeout_ms, &local);
        else rc = uds_cleanup_impl(timeout_ms, expect_dev, expect_ino);
        local.stage = runner->shm->stage;
        local.rc = rc;
        local.done = 1;
        *runner->shm = local;
        _exit(rc);
    }
    int outer_ms = timeout_ms + 250;
    int status_valid = 0;
    if (wait_child_ex(&pid, outer_ms, &st, &status_valid, interruptible)) {
        if (stop_child(&pid, 100, 1)) {
            runner->stuck_worker = pid;
            out->worker_unavail = 1;
            out->rc = 124;
            return 124;
        }
        /* If outer watchdog killed a probe before connect() even started (e.g.
         * slow filesystem lstat), or a non-interruptible cleanup/ident worker
         * timed out, treat as worker unavailability rather than responder stall
         * or lost cleanup state. */
        if (op == UDS_OP_CLEANUP || (!interruptible && op == UDS_OP_IDENT) ||
            (!stopping && op == UDS_OP_PROBE && !runner->shm->stage))
            out->worker_unavail = 1;
        out->rc = 124;
        return 124;
    }
    if (!status_valid) {
        if (runner->shm->done) {
            *out = *runner->shm;
            if (op == UDS_OP_PROBE && out->rc == 124 && !out->stage)
                out->worker_unavail = 1;
            return out->rc;
        }
        if (op == UDS_OP_CLEANUP || (!interruptible && op == UDS_OP_IDENT))
            out->worker_unavail = 1;
        out->rc = 1;
        return 1;
    }
    if (!WIFEXITED(st)) {
        if (op == UDS_OP_CLEANUP || (!interruptible && op == UDS_OP_IDENT))
            out->worker_unavail = 1;
        out->rc = stopping ? 124 : 1;
        return out->rc;
    }
    if (!runner->shm->done) {
        if (op == UDS_OP_CLEANUP || (!interruptible && op == UDS_OP_IDENT))
            out->worker_unavail = 1;
        out->rc = 1;
        return 1;
    }
    *out = *runner->shm;
    out->rc = WEXITSTATUS(st);
    if (op == UDS_OP_PROBE && out->rc == 124 && !out->stage)
        out->worker_unavail = 1;
    return out->rc;
}
static void uds_retry_peer_ident(struct uds_runner *runner, struct probe_result *pr)
{
    if (pr->has_peer_pid || !pr->stat_ok) return;
    struct probe_result id;
    if (run_uds_worker(runner, UDS_OP_IDENT, 250, 0, 0, 0, &id) == 0 &&
        id.has_peer_pid && id.stat_ok && id.stat_same &&
        id.dev == pr->dev && id.ino == pr->ino) {
        pr->has_peer_pid = 1;
        pr->peer_pid = id.peer_pid;
    }
}
static int probe_exec(struct uds_runner *runner, const char *path, int timeout, int *worker_unavail)
{
    int status = 0, status_valid = 0;
    if (worker_unavail) *worker_unavail = 0;
    if (runner && runner->stuck_worker > 0 && !reaped(&runner->stuck_worker, &status)) {
        if (worker_unavail) *worker_unavail = 1;
        return 125;
    }
    pid_t pid = launch(path, 0);
    if (pid < 0) {
        if (worker_unavail) *worker_unavail = 1;
        return 124;
    }
    if (wait_child_ex(&pid, timeout, &status, &status_valid, 1)) {
        if (stop_child(&pid, 100, 1)) {
            if (runner) runner->stuck_worker = pid;
            if (worker_unavail) *worker_unavail = 1;
            return 125;
        }
        return 124;
    }
    if (!status_valid) return 1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : (stopping ? 124 : 1);
}
static int probe_any(struct uds_runner *runner, const char *ext_probe, int timeout_ms,
                     struct probe_result *out)
{
    if (out) memset(out, 0, sizeof(*out));
    if (ext_probe) {
        int wu = 0;
        int rc = probe_exec(runner, ext_probe, timeout_ms, &wu);
        if (out) { out->rc = rc; out->worker_unavail = wu; }
        return rc;
    }
    return run_uds_worker(runner, UDS_OP_PROBE, timeout_ms, 0, 0, 1, out);
}
/* Non-interruptible (worst-case <= 1350ms including outer wait and forced kill):
 * SIGTERM arriving mid-cleanup must not abort removal of our own SIGKILLed stale
 * socket. Preserves *have_owned_sock if the worker was unavailable so a later
 * cycle can retry cleanup. */
static void cleanup_owned_stale_socket(struct uds_runner *runner, const char *ext_probe,
                                       int *have_owned_sock, dev_t owned_dev, ino_t owned_ino)
{
    if (ext_probe || !*have_owned_sock) {
        if (ext_probe) *have_owned_sock = 0;
        return;
    }
    struct probe_result res;
    int rc = run_uds_worker(runner, UDS_OP_CLEANUP, 500, owned_dev, owned_ino, 0, &res);
    if (res.worker_unavail || rc == 3 || rc == 124) return;
    *have_owned_sock = 0;
    if (rc == 0)
        fprintf(stderr, "[wireless-runtime] removed stale socket left by killed owned mDNS\n");
}
/* If our child was launched from a confirmed ENOENT path and died/was SIGKILLed
 * before any probe connected (pre-listen or <100ms bind-then-die window), confirm
 * the resulting socket remains refused across a brief 50ms settle (sparing any
 * concurrent live foreign binder in its bind()-before-listen() window), then pin
 * cleanup strictly to that first candidate's (dev, ino) so retries never target
 * a later replacement socket. */
static void cleanup_after_absent_launch(struct uds_runner *runner, const char *ext_probe,
                                        int *launched_from_absent, int *have_owned_sock,
                                        dev_t *owned_dev, ino_t *owned_ino)
{
    if (ext_probe || !*launched_from_absent) {
        if (ext_probe) *launched_from_absent = 0;
        return;
    }
    struct probe_result id_res;
    int id_rc = run_uds_worker(runner, UDS_OP_IDENT, 250, 0, 0, 0, &id_res);
    if (id_res.worker_unavail || id_rc == 3 || id_rc == 124) return;
    if (id_rc != 1 || !id_res.conn_refused || !id_res.stat_ok || !id_res.stat_same) {
        *launched_from_absent = 0;
        return;
    }
    uint64_t settle_start = now_ms();
    if (settle_start) {
        uint64_t settle_end = settle_start + 50;
        for (;;) {
            int rem = remaining_ms(settle_end);
            if (rem <= 0) break;
            (void)poll(NULL, 0, rem);
        }
    }
    *launched_from_absent = 0;
    *have_owned_sock = 1;
    *owned_dev = id_res.dev;
    *owned_ino = id_res.ino;
    cleanup_owned_stale_socket(runner, ext_probe, have_owned_sock, *owned_dev, *owned_ino);
}
/* Centralized fail-closed retirement of a direct mdnsd child.
 * In built-in UDS mode, SIGTERM is authorized ONLY after a live connect-only
 * identity check confirms peer_pid == *mdns with a stable socket inode. Any
 * detached, foreign, absent, or unavailable check fails closed to SIGKILL so
 * stock MU1316 udsserver_exit never blindly unlinks a replacement listener. */
static int retire_mdns(struct uds_runner *runner, const char *ext_probe, pid_t *mdns,
                       int grace_ms, int *have_owned_sock, dev_t *owned_dev, ino_t *owned_ino,
                       int *mdns_detached, int *launched_from_absent, int do_cleanup)
{
    if (*mdns <= 0) {
        if (do_cleanup && *have_owned_sock)
            cleanup_owned_stale_socket(runner, ext_probe, have_owned_sock, *owned_dev, *owned_ino);
        if (do_cleanup && !*have_owned_sock && launched_from_absent && *launched_from_absent)
            cleanup_after_absent_launch(runner, ext_probe, launched_from_absent,
                                        have_owned_sock, owned_dev, owned_ino);
        return 0;
    }
    if (ext_probe)
        return stop_child(mdns, grace_ms, 1);
    /* Always recheck current socket ownership before taking the detached
     * SIGKILL-only shortcut: if the original socket was restored before the
     * next steady-state IPC probe, SIGKILLing it would strand the socket. */
    struct probe_result id;
    int id_rc = run_uds_worker(runner, UDS_OP_IDENT, 250, 0, 0, 0, &id);
    if (id_rc == 0 && id.has_peer_pid && id.peer_pid == *mdns && id.stat_ok && id.stat_same) {
        *have_owned_sock = 1;
        *owned_dev = id.dev;
        *owned_ino = id.ino;
        if (launched_from_absent) *launched_from_absent = 0;
        int rc = stop_child(mdns, grace_ms, 1);
        if (!rc) {
            *mdns_detached = 0;
            if (do_cleanup && *have_owned_sock)
                cleanup_owned_stale_socket(runner, ext_probe, have_owned_sock, *owned_dev, *owned_ino);
        }
        return rc;
    }
    if (*mdns_detached) {
        *have_owned_sock = 0;
        if (launched_from_absent) *launched_from_absent = 0;
        int rc = stop_child_kill_only(mdns);
        if (!rc) *mdns_detached = 0;
        return rc;
    }
    int foreign_seen = 0;
    if (id.has_peer_pid && id.peer_pid != *mdns) {
        foreign_seen = 1;
        *have_owned_sock = 0;
        *mdns_detached = 1;
        if (launched_from_absent) *launched_from_absent = 0;
    } else if (id_rc == 2 || (id.stat_ok && *have_owned_sock &&
                              (id.dev != *owned_dev || id.ino != *owned_ino))) {
        *have_owned_sock = 0;
    }
    int rc = stop_child_kill_only(mdns);
    if (!rc) {
        *mdns_detached = 0;
        if (do_cleanup && *have_owned_sock)
            cleanup_owned_stale_socket(runner, ext_probe, have_owned_sock, *owned_dev, *owned_ino);
        else if (do_cleanup && !foreign_seen && launched_from_absent && *launched_from_absent)
            cleanup_after_absent_launch(runner, ext_probe, launched_from_absent,
                                        have_owned_sock, owned_dev, owned_ino);
    }
    return rc;
}

static int runtime_lock(const char *path)
{
    int fd = open(path, O_RDWR | O_CREAT, 0600);
    struct stat st; struct flock lock;
    if (fd < 0) return -1;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
        fchmod(fd, 0600) || fcntl(fd, F_SETFD, FD_CLOEXEC)) { close(fd); return -1; }
    memset(&lock, 0, sizeof(lock)); lock.l_type = F_WRLCK; lock.l_whence = SEEK_SET;
    if (fcntl(fd, F_SETLK, &lock)) { close(fd); return -1; }
    return fd;
}
/* Kernel locks distinguish factory wired teardown from a responder crash in
 * active wireless media. Both locks must identify the same wired owner. */
static pid_t lock_owner(const char *path)
{
    int fd = open(path, O_RDWR); struct flock held;
    if (fd < 0) return errno == ENOENT ? 0 : -1;
    memset(&held, 0, sizeof(held)); held.l_type = F_WRLCK; held.l_whence = SEEK_SET;
    int status = fcntl(fd, F_GETLK, &held); close(fd);
    return status ? -1 : held.l_type == F_UNLCK ? 0 : held.l_pid;
}
static pid_t wired_owner(void)
{
    pid_t owner = lock_owner(default_lock_path("CARPLAY_DIO_OWNER_LOCK",
        "/ramdisk/var/run/.carplay_dio_owner.lock", "/mnt/persist/.carplay_dio_owner.lock"));
    pid_t priority = lock_owner(default_lock_path("CARPLAY_DIO_WIRED_PRIORITY_LOCK",
        "/ramdisk/var/run/.carplay_dio_wired_priority.lock", "/mnt/persist/.carplay_dio_wired_priority.lock"));
    return owner > 1 && owner == priority ? owner : 0;
}
static int dio_owner_busy(void)
{
    const char *owner_path = default_lock_path("CARPLAY_DIO_OWNER_LOCK",
        "/ramdisk/var/run/.carplay_dio_owner.lock", "/mnt/persist/.carplay_dio_owner.lock");
    int fd = open(owner_path, O_RDWR);
    if (fd < 0) return errno != ENOENT;
    struct flock held;
    memset(&held, 0, sizeof(held));
    held.l_type = F_WRLCK;
    held.l_whence = SEEK_SET;
    int busy = fcntl(fd, F_GETLK, &held) || held.l_type != F_UNLCK;
    close(fd);
    return busy;
}
/* Non-blocking lock on CARPLAY_DIO_WIRED_PRIORITY_LOCK serializes idle owned
 * mdnsd restart against both wired and wireless dio_owner_exec claim paths.
 * Returns >= 0 fd on lock acquired, -1 on active contention (EACCES/EAGAIN),
 * -2 on non-contention error (errno preserved). */
static int try_lock_priority(void)
{
    const char *path = default_lock_path("CARPLAY_DIO_WIRED_PRIORITY_LOCK",
        "/ramdisk/var/run/.carplay_dio_wired_priority.lock",
        "/mnt/persist/.carplay_dio_wired_priority.lock");
    int fd = open(path, O_RDWR | O_CREAT, 0600);
    if (fd < 0) return -2;
    struct stat st;
    if (fstat(fd, &st) != 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -2;
    }
    if (!S_ISREG(st.st_mode)) { close(fd); errno = EINVAL; return -2; }
    if (st.st_uid != geteuid()) { close(fd); errno = EPERM; return -2; }
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -2;
    }
    struct flock lock;
    memset(&lock, 0, sizeof(lock));
    lock.l_type = F_WRLCK;
    lock.l_whence = SEEK_SET;
    if (fcntl(fd, F_SETLK, &lock) != 0) {
        int err = errno;
        close(fd);
        errno = err;
        return (err == EACCES || err == EAGAIN) ? -1 : -2;
    }
    return fd;
}
static void release_held_prio(struct uds_runner *runner, int *held_prio_fd, uint64_t *held_prio_until)
{
    runner->prio_fd = -1;
    if (*held_prio_fd >= 0) {
        close(*held_prio_fd);
        *held_prio_fd = -1;
    }
    *held_prio_until = 0;
}
static void maybe_release_expired_prio(struct uds_runner *runner, int *held_prio_fd, uint64_t *held_prio_until)
{
    if (*held_prio_fd >= 0 && (!*held_prio_until || now_ms() >= *held_prio_until))
        release_held_prio(runner, held_prio_fd, held_prio_until);
}

/* SI's identity-less CarPlay cleanup ends with a global `slay mdnsd`, and wired
 * dio_manager's CProcessHandler also stops mdnsd. Publish runtime pid on line 1
 * (kept single-token for sh `read MDNS_OWNER < marker`) and, when owned, our
 * direct mdnsd child pid on line 2 so wired dio_manager only spares our responder
 * and still terminates any mdnsd instance it launched itself. */
static const char *marker_path(void)
{
    return value("CP_MDNS_MARKER", "/tmp/carplay_mdns_managed");
}
static void marker_clear(void) { (void)unlink(marker_path()); }
static void marker_publish(pid_t mdns_pid)
{
    const char *path = marker_path();
    char text[64];
    int length = mdns_pid > 1
        ? snprintf(text, sizeof(text), "%ld\n%ld\n", (long)getpid(), (long)mdns_pid)
        : snprintf(text, sizeof(text), "%ld\n", (long)getpid());
    if (length <= 0 || (size_t)length >= sizeof(text)) { marker_clear(); return; }
    char tmp[512];
    int tn = snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", path, (long)getpid());
    if (tn > 0 && (size_t)tn < sizeof(tmp)) {
        int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            int complete = write(fd, text, (size_t)length) == (ssize_t)length;
            close(fd);
            if (complete && rename(tmp, path) == 0) return;
            (void)unlink(tmp);
        }
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    int complete = write(fd, text, (size_t)length) == (ssize_t)length;
    close(fd);
    if (!complete) marker_clear();
}

static int sleep_with_child_check(int delay_ms, pid_t *child, int *status, int *child_exited)
{
    if (delay_ms <= 0) return 0;
    uint64_t start = now_ms();
    if (!start) return -1;
    uint64_t end = start + (unsigned)delay_ms;
    while (!stopping) {
        if (*child > 0 && reaped(child, status)) {
            *child_exited = 1;
            return 0;
        }
        int rem = remaining_ms(end);
        if (rem <= 0) return 0;
        (void)poll(NULL, 0, rem < 100 ? rem : 100);
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--check-lock") == 0) {
        pid_t owner = lock_owner(default_lock_path("CP_MDNS_LOCK",
            "/ramdisk/var/run/.carplay_mdns_runtime.lock", "/mnt/persist/.carplay_mdns_runtime.lock"));
        return owner > 0 ? 75 : 0;
    }
    if (argc > 2 || !now_ms()) return 78;
    const char *home = value("H", "/mnt/app/root/hooks");
    /* No argument: supervise the installed bootstrap daemon. */
    char default_program[512];
    if (snprintf(default_program, sizeof(default_program), "%s/wireless-daemon", home) >= (int)sizeof(default_program)) return 78;
    const char *program = argc == 2 ? argv[1] : default_program;
    const char *si_endpoint = getenv("CP_SI_CONTROL");
    int si_mode = si_endpoint != NULL;
    if (si_mode && (si_endpoint[0] != '/' || strlen(si_endpoint)>100 ||
                    strstr(program, "wireless_dio_supervisor"))) return 78;
    struct sigaction action;
    memset(&action, 0, sizeof(action)); action.sa_handler = stop_signal;
    sigemptyset(&action.sa_mask);
    sigaction(SIGTERM, &action, NULL); sigaction(SIGINT, &action, NULL);
    sigaction(SIGHUP, &action, NULL);
    struct sigaction ignore;
    memset(&ignore, 0, sizeof(ignore)); ignore.sa_handler = SIG_IGN;
    sigemptyset(&ignore.sa_mask);
    sigaction(SIGPIPE, &ignore, NULL);
    /* Explicitly restore SIGCHLD so an inherited SIG_IGN never discards waitpid status. */
    struct sigaction chld_dfl;
    memset(&chld_dfl, 0, sizeof(chld_dfl)); chld_dfl.sa_handler = SIG_DFL;
    sigemptyset(&chld_dfl.sa_mask);
    sigaction(SIGCHLD, &chld_dfl, NULL);
    const char *ext_probe = getenv("CP_MDNS_PROBE");
    if (ext_probe && !*ext_probe) ext_probe = NULL;
    const char *binary = value("CP_MDNS_BINARY", "/mnt/app/armle/usr/sbin/mdnsd");
    int deadline = number("CP_MDNS_READY_MS", 8000, 500, 30000);
    int probe_ms = number("CP_MDNS_PROBE_MS", 1000, 100, 3000);
    int health_ms = number("CP_MDNS_HEALTH_MS", 5000, 200, 30000);
    int default_ipc_ms = health_ms <= 20000 ? health_ms * 3 : 60000;
    int ipc_ms = number_clamped("CP_MDNS_IPC_HEALTH_MS", default_ipc_ms, 1, health_ms, 60000);
    int probe_timeout_limit = number("CP_MDNS_PROBE_TIMEOUT_LIMIT", 3, 1, 10);
    int stop_ms = number("CP_RUNTIME_STOP_MS", 25000, 1000, 60000);
    int lock = runtime_lock(default_lock_path("CP_MDNS_LOCK",
        "/ramdisk/var/run/.carplay_mdns_runtime.lock", "/mnt/persist/.carplay_mdns_runtime.lock"));
    if (lock < 0) { fprintf(stderr, "[wireless-runtime] runtime already owned or lock unavailable\n"); return 75; }
    struct uds_runner runner;
    runner.stuck_worker = -1;
    runner.lock_fd = lock;
    runner.prio_fd = -1;
    runner.shm = NULL;
    if (!ext_probe) {
        void *mapped = mmap(NULL, sizeof(*runner.shm), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
        if (mapped == MAP_FAILED) {
            fprintf(stderr, "[wireless-runtime] probe shared memory unavailable\n");
            close(lock);
            return 78;
        }
        runner.shm = (struct probe_result *)mapped;
    }
    pid_t mdns = -1, child = -1;
    int have_owned_sock = 0, have_observed_sock = 0, mdns_detached = 0;
    int launched_from_absent = 0, marker_published_mdns = 0;
    dev_t owned_dev = 0, obs_dev = 0;
    ino_t owned_ino = 0, obs_ino = 0;
    int restart_streak = 0;
    uint64_t healthy_since = 0;
    int held_prio_fd = -1;
    uint64_t held_prio_until = 0;
    int skip_backoff = 0, reacquire_prio = 0;
    int result = 1, status = 0;
    pid_t handoff = 0;
    static const int restart_backoffs[] = { 0, 200, 500, 1000, 2000, 5000 };
restart:
    result = 1; handoff = 0;
    int start_deferred = 0;
    if ((ext_probe && access(ext_probe, X_OK)) || (child <= 0 && access(program, X_OK))) goto done;
    handoff = si_mode ? 0 : wired_owner();
    if (handoff > 1) goto done;
    int do_backoff = !skip_backoff;
    skip_backoff = 0;
    int want_prio = reacquire_prio;
    reacquire_prio = 0;
    if (do_backoff && si_mode && child > 0 && restart_streak > 0) {
        release_held_prio(&runner, &held_prio_fd, &held_prio_until);
        int idx = restart_streak < 6 ? restart_streak : 5;
        int child_exited = 0;
        if (sleep_with_child_check(restart_backoffs[idx], &child, &status, &child_exited)) goto done;
        if (stopping) { if (child > 0) result = 0; goto done; }
        if (child_exited) {
            result = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
            goto done;
        }
        if (want_prio && mdns <= 0) {
            int prio_fd = try_lock_priority();
            if (prio_fd == -1) {
                reacquire_prio = 1;
                fprintf(stderr, "[wireless-runtime] priority lock busy after backoff; deferring mDNS restart and retaining bootstrap\n");
                start_deferred = 1;
                goto enter_loop;
            }
            if (prio_fd >= 0) {
                held_prio_fd = prio_fd;
                runner.prio_fd = prio_fd;
                uint64_t pnow = now_ms();
                held_prio_until = pnow ? pnow + 1500 : 0;
            }
        }
    }
    maybe_release_expired_prio(&runner, &held_prio_fd, &held_prio_until);
    if (mdns <= 0 && have_owned_sock)
        cleanup_owned_stale_socket(&runner, ext_probe, &have_owned_sock, owned_dev, owned_ino);
    if (mdns <= 0 && !have_owned_sock && launched_from_absent)
        cleanup_after_absent_launch(&runner, ext_probe, &launched_from_absent,
                                    &have_owned_sock, &owned_dev, &owned_ino);
    if (si_mode && child > 0 && mdns <= 0 && (have_owned_sock || launched_from_absent)) {
        fprintf(stderr, "[wireless-runtime] UDS cleanup pending; deferring recovery and retaining bootstrap\n");
        start_deferred = 1;
        goto enter_loop;
    }
    struct probe_result pr;
    int restore_step_ms = probe_ms;
    if (held_prio_fd >= 0 && held_prio_until) {
        int prio_rem = remaining_ms(held_prio_until);
        if (prio_rem <= 0)
            release_held_prio(&runner, &held_prio_fd, &held_prio_until);
        else if (prio_rem < restore_step_ms)
            restore_step_ms = prio_rem;
    }
    int ready = probe_any(&runner, ext_probe, restore_step_ms, &pr);
    maybe_release_expired_prio(&runner, &held_prio_fd, &held_prio_until);
    if (si_mode && child > 0 && pr.worker_unavail) {
        fprintf(stderr, "[wireless-runtime] UDS probe worker unavailable during restore; deferring recovery and retaining bootstrap\n");
        start_deferred = 1;
        goto enter_loop;
    }
    if (si_mode && child > 0 && !ext_probe && ready == 1 && (pr.conn_refused || pr.transport_drop))
        ready = 124;
    if (si_mode && child > 0 && ready == 124) {
        int recovery_timeouts = 1;
        while (!stopping && ready == 124 && !pr.worker_unavail && recovery_timeouts < probe_timeout_limit) {
            maybe_release_expired_prio(&runner, &held_prio_fd, &held_prio_until);
            if (reaped(&child, &status)) {
                result = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
                goto done;
            }
            fprintf(stderr, "[wireless-runtime] mDNS restore probe timed out (%d/%d); retaining bootstrap\n",
                    recovery_timeouts, probe_timeout_limit);
            int rsleep_ms = 100;
            if (held_prio_fd >= 0 && held_prio_until) {
                int prio_rem = remaining_ms(held_prio_until);
                if (prio_rem <= 0) {
                    release_held_prio(&runner, &held_prio_fd, &held_prio_until);
                    rsleep_ms = 0;
                } else if (prio_rem < rsleep_ms) {
                    rsleep_ms = prio_rem;
                }
            }
            if (rsleep_ms > 0) (void)poll(NULL, 0, rsleep_ms);
            if (stopping) break;
            maybe_release_expired_prio(&runner, &held_prio_fd, &held_prio_until);
            int retry_step_ms = probe_ms;
            if (held_prio_fd >= 0 && held_prio_until) {
                int prio_rem = remaining_ms(held_prio_until);
                if (prio_rem <= 0)
                    release_held_prio(&runner, &held_prio_fd, &held_prio_until);
                else if (prio_rem < retry_step_ms)
                    retry_step_ms = prio_rem;
            }
            ready = probe_any(&runner, ext_probe, retry_step_ms, &pr);
            maybe_release_expired_prio(&runner, &held_prio_fd, &held_prio_until);
            if (pr.worker_unavail) break;
            if (!ext_probe && ready == 1 && (pr.conn_refused || pr.transport_drop))
                ready = 124;
            if (ready == 124) ++recovery_timeouts;
        }
    }
    if (stopping) { if (child > 0) result = 0; goto done; }
    if (child > 0 && reaped(&child, &status)) {
        result = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
        goto done;
    }
    if (si_mode && child > 0 && pr.worker_unavail) {
        fprintf(stderr, "[wireless-runtime] UDS probe worker unavailable during restore; deferring recovery and retaining bootstrap\n");
        start_deferred = 1;
        goto enter_loop;
    }
    if (!ready) {
        if (mdns <= 0) {
            have_owned_sock = 0;
            mdns_detached = 0;
            launched_from_absent = 0;
        } else if (!ext_probe) {
            launched_from_absent = 0;
            if (!pr.has_peer_pid) uds_retry_peer_ident(&runner, &pr);
            if (pr.stat_same && pr.has_peer_pid && pr.peer_pid == mdns) {
                have_owned_sock = 1; owned_dev = pr.dev; owned_ino = pr.ino;
                mdns_detached = 0;
            } else {
                have_owned_sock = 0;
                mdns_detached = 1;
            }
        }
        if (!ext_probe && pr.stat_ok) {
            have_observed_sock = 1; obs_dev = pr.dev; obs_ino = pr.ino;
        }
        fprintf(stderr, (mdns > 0 && !mdns_detached)
                ? "[wireless-runtime] owned mDNS remains ready\n"
                : "[wireless-runtime] mDNS adopted; external responder preserved\n");
    } else if (ready == 2) {
        have_owned_sock = 0;
        have_observed_sock = 0;
        if (mdns > 0) {
            if (reaped(&mdns, &status)) {
                mdns_detached = 0;
                cleanup_after_absent_launch(&runner, ext_probe, &launched_from_absent,
                                            &have_owned_sock, &owned_dev, &owned_ino);
                skip_backoff = 1;
                goto restart;
            }
            if (!si_mode) goto done;
            /* In SI mode a wired dio_manager session can spawn and later stop
             * its own mdnsd, unlinking /var/run/mdnsd/mdnsd while our original
             * foreground mdnsd child is still alive on an unlinked socket. */
            fprintf(stderr, "[wireless-runtime] stopping orphaned mDNS child=%ld before restart\n", (long)mdns);
            marker_publish(-1);
            marker_published_mdns = 0;
            if (retire_mdns(&runner, ext_probe, &mdns, 3000, &have_owned_sock, &owned_dev, &owned_ino,
                            &mdns_detached, &launched_from_absent, 1))
                goto done;
            if (stopping) { if (child > 0) result = 0; goto done; }
            if (child > 0 && reaped(&child, &status)) {
                result = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
                goto done;
            }
            /* Re-enter discovery before launching so any foreign listener that
             * arrived between ENOENT and retirement is adopted rather than
             * overwritten, and any pending cleanup deferral is honored. */
            skip_backoff = 1;
            goto restart;
        }
        mdns_detached = 0;
        launched_from_absent = 0;
        const char *dir = value("CP_MDNS_RUN_DIR", "/var/run/mdnsd");
        struct stat st;
        if (stat(dir, &st) && (errno != ENOENT || mkdir(dir, 0755) || stat(dir, &st))) {
            fprintf(stderr, "[wireless-runtime] mDNS run directory unavailable\n"); goto done;
        }
        if (!S_ISDIR(st.st_mode) || access(binary, X_OK)) {
            fprintf(stderr, "[wireless-runtime] mDNS directory/binary invalid\n"); goto done;
        }
        if (stopping) { if (child > 0) result = 0; goto done; }
        mdns = launch(binary, 1);
        if (mdns < 0) goto done;
        if (!ext_probe) launched_from_absent = 1;
        if (si_mode && child > 0 && restart_streak < 10) ++restart_streak;
        fprintf(stderr, "[wireless-runtime] mDNS child=%ld starting\n", (long)mdns);
        uint64_t end = now_ms() + (unsigned)deadline;
        while (!stopping && now_ms() && now_ms() < end) {
            maybe_release_expired_prio(&runner, &held_prio_fd, &held_prio_until);
            if (reaped(&mdns, &status)) break;
            if (child > 0 && reaped(&child, &status)) {
                result = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
                goto done;
            }
            int rem = remaining_ms(end);
            if (rem <= 0) break;
            int step_ms = rem < probe_ms ? rem : probe_ms;
            if (held_prio_fd >= 0 && held_prio_until) {
                int prio_rem = remaining_ms(held_prio_until);
                if (prio_rem <= 0) {
                    release_held_prio(&runner, &held_prio_fd, &held_prio_until);
                } else if (prio_rem < step_ms) {
                    step_ms = prio_rem;
                }
            }
            ready = probe_any(&runner, ext_probe, step_ms, &pr);
            maybe_release_expired_prio(&runner, &held_prio_fd, &held_prio_until);
            if (!ext_probe && !pr.worker_unavail) {
                if (pr.has_peer_pid && pr.peer_pid == mdns && pr.stat_ok && pr.stat_same) {
                    have_owned_sock = 1; owned_dev = pr.dev; owned_ino = pr.ino;
                    mdns_detached = 0;
                    launched_from_absent = 0;
                } else if (pr.has_peer_pid && pr.peer_pid != mdns) {
                    have_owned_sock = 0;
                    mdns_detached = 1;
                    launched_from_absent = 0;
                } else if (have_owned_sock && pr.stat_ok &&
                           (pr.dev != owned_dev || pr.ino != owned_ino || (!pr.stat_same && !pr.post_stat_err))) {
                    have_owned_sock = 0;
                    mdns_detached = 1;
                }
            }
            if (!ready) break;
            int transient_err = pr.worker_unavail ||
                                (!ext_probe && ready == 1 &&
                                 (pr.conn_refused || (si_mode && child > 0 && pr.transport_drop)));
            if (ready != 2 && ready != 124 && !transient_err) goto done;
            rem = remaining_ms(end);
            if (rem <= 0) break;
            int sleep_ms = rem < 100 ? rem : 100;
            if (held_prio_fd >= 0 && held_prio_until) {
                int prio_rem = remaining_ms(held_prio_until);
                if (prio_rem <= 0) {
                    release_held_prio(&runner, &held_prio_fd, &held_prio_until);
                    sleep_ms = 0;
                } else if (prio_rem < sleep_ms) {
                    sleep_ms = prio_rem;
                }
            }
            if (sleep_ms > 0) (void)poll(NULL, 0, sleep_ms);
            maybe_release_expired_prio(&runner, &held_prio_fd, &held_prio_until);
        }
        if (stopping) { if (child > 0) result = 0; goto done; }
        if (child > 0 && reaped(&child, &status)) {
            result = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
            goto done;
        }
        int mdns_dead = reaped(&mdns, &status);
        if (mdns_dead) {
            mdns_detached = 0;
            cleanup_owned_stale_socket(&runner, ext_probe, &have_owned_sock, owned_dev, owned_ino);
            if (!have_owned_sock)
                cleanup_after_absent_launch(&runner, ext_probe, &launched_from_absent,
                                            &have_owned_sock, &owned_dev, &owned_ino);
            if (si_mode && child > 0) {
                marker_publish(-1);
                marker_published_mdns = 0;
                fprintf(stderr, "[wireless-runtime] newly launched mDNS exited before ready; retrying\n");
                goto restart;
            }
            goto done;
        }
        if (ready) {
            int deferrable = (pr.worker_unavail || ready == 124 || ready == 2 ||
                              (!ext_probe && ready == 1 && (pr.conn_refused || pr.transport_drop)));
            if (si_mode && child > 0 && deferrable && (pr.worker_unavail || dio_owner_busy())) {
                fprintf(stderr, "[wireless-runtime] mDNS readiness timed out during active session; deferring recovery and retaining bootstrap\n");
                if (!ext_probe && pr.stat_ok) {
                    have_observed_sock = 1; obs_dev = pr.dev; obs_ino = pr.ino;
                }
                start_deferred = 1;
            } else {
                goto done;
            }
        } else {
            if (!ext_probe) {
                if (!pr.has_peer_pid) uds_retry_peer_ident(&runner, &pr);
                if (pr.stat_ok) { have_observed_sock = 1; obs_dev = pr.dev; obs_ino = pr.ino; }
                if (pr.stat_same && pr.has_peer_pid && pr.peer_pid == mdns) {
                    have_owned_sock = 1; owned_dev = pr.dev; owned_ino = pr.ino;
                    mdns_detached = 0;
                    launched_from_absent = 0;
                } else if (pr.has_peer_pid && pr.peer_pid != mdns) {
                    /* Foreign listener won bind() before our child: retire our losing child immediately. */
                    have_owned_sock = 0;
                    launched_from_absent = 0;
                    mdns_detached = 1;
                    if (!stop_child_kill_only(&mdns))
                        mdns_detached = 0;
                } else {
                    /* Healthy reply without peer credentials: keep child alive without authorizing blind TERM unlink. */
                    have_owned_sock = 0;
                    launched_from_absent = 0;
                    mdns_detached = 1;
                }
            }
            fprintf(stderr, "[wireless-runtime] mDNS ready via IPC\n");
        }
    } else if (si_mode && child > 0 && ready == 124 && dio_owner_busy()) {
        fprintf(stderr, "[wireless-runtime] mDNS restore timed out during active session; deferring recovery and retaining bootstrap\n");
        if (mdns > 0 && !ext_probe) {
            if (pr.has_peer_pid && pr.peer_pid != mdns) {
                have_owned_sock = 0;
                mdns_detached = 1;
                launched_from_absent = 0;
            } else if (pr.has_peer_pid && pr.peer_pid == mdns && pr.stat_ok && pr.stat_same) {
                have_owned_sock = 1; owned_dev = pr.dev; owned_ino = pr.ino;
                mdns_detached = 0;
                launched_from_absent = 0;
            }
        }
        start_deferred = 1;
    } else {
        fprintf(stderr, "[wireless-runtime] mDNS IPC unknown/unresponsive status=%d; no responder started\n", ready);
        goto done;
    }
enter_loop:
    if (setenv("CP_MDNS_MANAGED", "1", 1) ||
        setenv("CP_MDNS_BINARY", binary, 1)) goto done;
    {
        pid_t pub = (mdns > 0 && !mdns_detached && (ext_probe || (have_owned_sock && !start_deferred))) ? mdns : -1;
        marker_publish(pub);
        marker_published_mdns = (pub > 1);
    }
    release_held_prio(&runner, &held_prio_fd, &held_prio_until);
    if (child <= 0) {
        child = launch(program, 0);
        if (child < 0) goto done;
        fprintf(stderr, "[wireless-runtime] %s child=%ld\n", si_mode ? "bootstrap" : "supervisor", (long)child);
    }
    uint64_t loop_start = now_ms();
    if (!loop_start) { result = 1; goto done; }
    uint64_t next_health = loop_start + (unsigned)health_ms;
    uint64_t next_ipc = ext_probe ? next_health : (loop_start + (unsigned)ipc_ms);
    int probe_timeouts = start_deferred ? probe_timeout_limit : 0;
    int timeout_deferred = start_deferred;
    int start_pending = start_deferred && mdns > 0 && !mdns_detached && !have_owned_sock;
    int stuck_logged = 0;
    if (!start_deferred && healthy_since == 0) healthy_since = loop_start;
    if (start_deferred) healthy_since = 0;
    result = 0;
    while (!stopping) {
        if (reaped(&child, &status)) {
            result = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
            break;
        }
        handoff = si_mode ? 0 : wired_owner();
        if (handoff > 1) { result = 0; break; }
        if (mdns > 0 && reaped(&mdns, &status)) {
            mdns_detached = 0;
            start_pending = 0;
            cleanup_owned_stale_socket(&runner, ext_probe, &have_owned_sock, owned_dev, owned_ino);
            if (!have_owned_sock)
                cleanup_after_absent_launch(&runner, ext_probe, &launched_from_absent,
                                            &have_owned_sock, &owned_dev, &owned_ino);
            if (si_mode) {
                marker_publish(-1);
                marker_published_mdns = 0;
                healthy_since = 0;
                fprintf(stderr, "[wireless-runtime] restoring mDNS; SI bootstrap retained\n");
                goto restart;
            }
            handoff = wired_owner();
            fprintf(stderr, "[wireless-runtime] owned mDNS exited\n"); result = 1; break;
        }
        uint64_t now = now_ms();
        if (!now) { result = 1; break; }
        int health_due = (now >= next_health);
        int ipc_due = (!ext_probe && now >= next_ipc);
        if (health_due || ipc_due) {
            if (mdns <= 0 && have_owned_sock)
                cleanup_owned_stale_socket(&runner, ext_probe, &have_owned_sock, owned_dev, owned_ino);
            if (mdns <= 0 && !have_owned_sock && launched_from_absent)
                cleanup_after_absent_launch(&runner, ext_probe, &launched_from_absent,
                                            &have_owned_sock, &owned_dev, &owned_ino);
            int health = 0;
            int ran_ipc = 0;
            int busy_before = 0;
            int force_next_ipc = 0;
            int cleanup_deferred = 0;
            struct probe_result hpr;
            memset(&hpr, 0, sizeof(hpr));
            if (si_mode && mdns <= 0 && (have_owned_sock || launched_from_absent)) {
                /* Own stale socket cleanup still pending (worker unavailable or unlink
                 * failed): do not probe our own uncleaned stale socket as external. */
                hpr.worker_unavail = 1;
                cleanup_deferred = 1;
                health = 124;
            } else if (ext_probe) {
                busy_before = si_mode ? dio_owner_busy() : 0;
                health = probe_exec(&runner, ext_probe, probe_ms, &hpr.worker_unavail);
                ran_ipc = 1;
            } else {
                int owner_busy_now = (si_mode && timeout_deferred) ? dio_owner_busy() : 0;
                int need_ipc = ipc_due || (probe_timeouts > 0 && !timeout_deferred) ||
                               (timeout_deferred && !owner_busy_now);
                if (!need_ipc) {
                    struct probe_result st_res;
                    int st_rc = run_uds_worker(&runner, UDS_OP_STAT, 250, 0, 0, 1, &st_res);
                    if (stopping) break;
                    if (st_res.worker_unavail) {
                        hpr.worker_unavail = 1;
                        health = 124;
                    } else if (st_rc == 124) {
                        /* Never treat a slow stat alone as a responder timeout: run real IPC. */
                        need_ipc = 1;
                    } else if (st_rc == 2) {
                        health = 2;
                    } else if (st_rc != 0) {
                        health = st_rc;
                    } else if (st_res.stat_ok) {
                        if (start_pending) {
                            /* Pending child (or foreign peer) just bound the socket: probe now. */
                            need_ipc = 1;
                        } else if (have_owned_sock && (st_res.dev != owned_dev || st_res.ino != owned_ino)) {
                            have_owned_sock = 0;
                            mdns_detached = 1;
                            launched_from_absent = 0;
                            marker_publish(-1);
                            marker_published_mdns = 0;
                            probe_timeouts = 0;
                            timeout_deferred = 0;
                            need_ipc = 1;
                        } else if (have_observed_sock && (st_res.dev != obs_dev || st_res.ino != obs_ino)) {
                            need_ipc = 1;
                        }
                    }
                }
                if (need_ipc) {
                    busy_before = si_mode ? (timeout_deferred ? owner_busy_now : dio_owner_busy()) : 0;
                    health = run_uds_worker(&runner, UDS_OP_PROBE, probe_ms, 0, 0, 1, &hpr);
                    ran_ipc = 1;
                    int swapped_mid_probe = 0;
                    if (!hpr.worker_unavail) {
                        if (hpr.stat_ok) {
                            if (have_owned_sock &&
                                (hpr.dev != owned_dev || hpr.ino != owned_ino || (!hpr.stat_same && !hpr.post_stat_err))) {
                                have_owned_sock = 0;
                                mdns_detached = 1;
                                launched_from_absent = 0;
                                marker_publish(-1);
                                marker_published_mdns = 0;
                                probe_timeouts = 0;
                                timeout_deferred = 0;
                                if (!hpr.stat_same && !hpr.post_stat_err && (!hpr.has_peer_pid || hpr.peer_pid == mdns))
                                    swapped_mid_probe = 1;
                            }
                            have_observed_sock = 1; obs_dev = hpr.dev; obs_ino = hpr.ino;
                        }
                        if (hpr.has_peer_pid && mdns > 0 && hpr.peer_pid != mdns) {
                            int was_detached = mdns_detached;
                            have_owned_sock = 0;
                            mdns_detached = 1;
                            launched_from_absent = 0;
                            start_pending = 0;
                            marker_publish(-1);
                            marker_published_mdns = 0;
                            if (!was_detached) {
                                probe_timeouts = 0;
                                timeout_deferred = 0;
                            }
                        } else if (mdns > 0 && hpr.has_peer_pid && hpr.peer_pid == mdns &&
                                   hpr.stat_ok && hpr.stat_same) {
                            have_owned_sock = 1; owned_dev = hpr.dev; owned_ino = hpr.ino;
                            mdns_detached = 0;
                            launched_from_absent = 0;
                            if (!health) {
                                start_pending = 0;
                                if (!marker_published_mdns) {
                                    marker_publish(mdns);
                                    marker_published_mdns = 1;
                                }
                            }
                        }
                        if (swapped_mid_probe &&
                            (health == 124 || (si_mode && health == 1 && (hpr.conn_refused || hpr.transport_drop)))) {
                            /* Timeout/drop belonged to our now-replaced child, not the new listener:
                             * re-probe the replacement cleanly on the next health tick. */
                            health = 0;
                            ran_ipc = 0;
                            force_next_ipc = 1;
                        }
                    }
                }
            }
            if (stopping) break;
            if (hpr.worker_unavail) {
                /* A wedged QNX io-pkt worker (or unresolved stale cleanup) must not
                 * be blamed on mdnsd or trigger destructive responder teardown. */
                if (!stuck_logged) {
                    stuck_logged = 1;
                    fprintf(stderr, cleanup_deferred
                            ? "[wireless-runtime] UDS cleanup deferred; retaining %s\n"
                            : "[wireless-runtime] UDS probe worker unavailable; retaining %s\n",
                            si_mode ? "bootstrap" : "supervisor");
                }
            } else if (!health) {
                stuck_logged = 0;
                if (ran_ipc) {
                    if (timeout_deferred || probe_timeouts > 0)
                        fprintf(stderr, "[wireless-runtime] mDNS IPC recovered\n");
                    probe_timeouts = 0;
                    timeout_deferred = 0;
                    start_pending = 0;
                    reacquire_prio = 0;
                    uint64_t ok_now = now_ms();
                    if (healthy_since == 0) healthy_since = ok_now;
                    else if (ok_now && ok_now - healthy_since >= 60000) restart_streak = 0;
                }
            } else if (mdns > 0 && reaped(&mdns, &status)) {
                mdns_detached = 0;
                start_pending = 0;
                cleanup_owned_stale_socket(&runner, ext_probe, &have_owned_sock, owned_dev, owned_ino);
                if (!have_owned_sock)
                    cleanup_after_absent_launch(&runner, ext_probe, &launched_from_absent,
                                                &have_owned_sock, &owned_dev, &owned_ino);
                if (si_mode) {
                    marker_publish(-1);
                    marker_published_mdns = 0;
                    healthy_since = 0;
                    fprintf(stderr, "[wireless-runtime] restoring mDNS; SI bootstrap retained\n");
                    goto restart;
                }
                handoff = wired_owner();
                fprintf(stderr, "[wireless-runtime] owned mDNS exited\n"); result = 1; break;
            } else {
                stuck_logged = 0;
                /* On QNX io-pkt a full AF_UNIX accept queue returns ECONNREFUSED,
                 * and stock mdnsd udsserver_exit closes sockets before unlinking.
                 * In steady-state SI mode route those transient transport losses
                 * through timeout/defer/recovery instead of killing wireless-daemon. */
                if (si_mode && !ext_probe && health == 1 && (hpr.conn_refused || hpr.transport_drop))
                    health = 124;
                if (health == 124) {
                    healthy_since = 0;
                    if (probe_timeouts < probe_timeout_limit) ++probe_timeouts;
                    if (probe_timeouts < probe_timeout_limit) {
                        fprintf(stderr, "[wireless-runtime] mDNS probe timed out (%d/%d); retaining %s\n",
                                probe_timeouts, probe_timeout_limit, si_mode ? "bootstrap" : "supervisor");
                    } else if (si_mode) {
                        if (busy_before || dio_owner_busy()) {
                            if (!timeout_deferred) {
                                timeout_deferred = 1;
                                fprintf(stderr, "[wireless-runtime] mDNS IPC timed out during active session; deferring recovery and retaining bootstrap\n");
                            }
                        } else if (mdns > 0 && !mdns_detached) {
                            int prio_fd = try_lock_priority();
                            int prio_err = errno;
                            if (prio_fd == -1 || dio_owner_busy()) {
                                if (prio_fd >= 0) close(prio_fd);
                                if (!timeout_deferred) {
                                    timeout_deferred = 1;
                                    fprintf(stderr, "[wireless-runtime] mDNS IPC timed out during active session; deferring recovery and retaining bootstrap\n");
                                }
                            } else {
                                if (prio_fd == -2)
                                    fprintf(stderr, "[wireless-runtime] priority lock unavailable (errno=%d); proceeding with idle mDNS restart\n", prio_err);
                                fprintf(stderr, "[wireless-runtime] restarting unresponsive owned mDNS child=%ld; SI bootstrap retained\n", (long)mdns);
                                marker_publish(-1);
                                marker_published_mdns = 0;
                                held_prio_fd = prio_fd;
                                runner.prio_fd = prio_fd;
                                uint64_t pnow = now_ms();
                                held_prio_until = (prio_fd >= 0 && pnow) ? pnow + 1500 : 0;
                                int stop_rc = retire_mdns(&runner, ext_probe, &mdns, 1500,
                                                          &have_owned_sock, &owned_dev, &owned_ino,
                                                          &mdns_detached, &launched_from_absent, 1);
                                if (stop_rc) {
                                    release_held_prio(&runner, &held_prio_fd, &held_prio_until);
                                    fprintf(stderr, "[wireless-runtime] unresponsive owned mDNS could not be stopped\n");
                                    result = 1; break;
                                }
                                if (stopping) {
                                    release_held_prio(&runner, &held_prio_fd, &held_prio_until);
                                    break;
                                }
                                if (reaped(&child, &status)) {
                                    release_held_prio(&runner, &held_prio_fd, &held_prio_until);
                                    result = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
                                    break;
                                }
                                if (restart_streak > 0) {
                                    reacquire_prio = 1;
                                    release_held_prio(&runner, &held_prio_fd, &held_prio_until);
                                } else if (held_prio_fd >= 0) {
                                    /* Refresh the bounded relaunch window after retire_mdns() so a
                                     * TERM-ignoring child does not exhaust the hold before launch. */
                                    uint64_t rnow = now_ms();
                                    held_prio_until = rnow ? rnow + 1500 : 0;
                                }
                                start_pending = 0;
                                goto restart;
                            }
                        } else {
                            fprintf(stderr, "[wireless-runtime] adopted external mDNS unresponsive status=124\n");
                            result = 1; break;
                        }
                    } else {
                        handoff = wired_owner();
                        fprintf(stderr, "[wireless-runtime] mDNS IPC lost status=%d\n", health); result = 1; break;
                    }
                } else if (si_mode && health == 2) {
                    if (start_pending && mdns > 0 && !mdns_detached && dio_owner_busy()) {
                        /* Pending replacement child has not finished binding yet while a
                         * CarPlay session is active: retain it instead of recycling it. */
                        timeout_deferred = 1;
                    } else {
                        if (mdns > 0 && !ext_probe) {
                            marker_publish(-1);
                            marker_published_mdns = 0;
                        }
                        start_pending = 0;
                        have_owned_sock = 0;
                        have_observed_sock = 0;
                        healthy_since = 0;
                        fprintf(stderr, "[wireless-runtime] mDNS IPC absent; restoring mDNS with SI bootstrap retained\n");
                        goto restart;
                    }
                } else {
                    handoff = si_mode ? 0 : wired_owner();
                    fprintf(stderr, "[wireless-runtime] mDNS IPC lost status=%d\n", health); result = 1; break;
                }
            }
            uint64_t after = now_ms();
            if (!after) { result = 1; break; }
            if (health_due || ran_ipc) next_health = after + (unsigned)health_ms;
            if (force_next_ipc) next_ipc = after + (unsigned)health_ms;
            else if (ran_ipc || ipc_due) next_ipc = after + (unsigned)ipc_ms;
        }
        (void)poll(NULL, 0, 100);
    }
done:
    release_held_prio(&runner, &held_prio_fd, &held_prio_until);
    /* From here discovery is no longer supervised (shutdown, failure, or a
     * factory wired owner): the stock cleanup may act as it always did. */
    marker_clear();
    marker_published_mdns = 0;
    /* The DIO supervisor may refuse to stop while a session is still active.
     * In that case keep mDNS alive and do not force-kill the supervisor. */
    if (child > 0 && stop_child(&child, stop_ms, 0)) {
        fprintf(stderr, "[wireless-runtime] supervisor did not finish; mDNS preserved for recovery\n");
        result = 1;
    } else {
        if (handoff > 1) {
            fprintf(stderr, "[wireless-runtime] wired owner active; wireless supervisor suspended\n");
            /* A connected wired owner may remain indefinitely. This is an
             * interruptible supervision state, with no child wait or IPC. */
            pid_t priority;
            do {
                if (mdns > 0 && reaped(&mdns, &status)) mdns_detached = 0;
                priority = lock_owner(default_lock_path("CARPLAY_DIO_WIRED_PRIORITY_LOCK",
                    "/ramdisk/var/run/.carplay_dio_wired_priority.lock", "/mnt/persist/.carplay_dio_wired_priority.lock"));
                if (!stopping && priority > 0) (void)poll(NULL, 0, 100);
            } while (!stopping && priority > 0);
            if (mdns > 0 && reaped(&mdns, &status)) mdns_detached = 0;
            if (stopping) {
                if (mdns <= 0 && !dio_owner_busy()) {
                    if (have_owned_sock)
                        cleanup_owned_stale_socket(&runner, ext_probe, &have_owned_sock, owned_dev, owned_ino);
                    if (!have_owned_sock && launched_from_absent)
                        cleanup_after_absent_launch(&runner, ext_probe, &launched_from_absent,
                                                    &have_owned_sock, &owned_dev, &owned_ino);
                }
                result = mdns > 0 ? 1 : 0;
                goto finish;
            }
            if (priority < 0 || lock_owner(default_lock_path("CARPLAY_DIO_OWNER_LOCK",
                    "/ramdisk/var/run/.carplay_dio_owner.lock", "/mnt/persist/.carplay_dio_owner.lock")) != 0)
                goto finish;
            if (mdns <= 0 && have_owned_sock)
                cleanup_owned_stale_socket(&runner, ext_probe, &have_owned_sock, owned_dev, owned_ino);
            if (mdns <= 0 && !have_owned_sock && launched_from_absent)
                cleanup_after_absent_launch(&runner, ext_probe, &launched_from_absent,
                                            &have_owned_sock, &owned_dev, &owned_ino);
            fprintf(stderr, "[wireless-runtime] wired release; restoring mDNS and supervisor\n");
            goto restart;
        }
        /* A supervisor can leave an owner after refusing QUIESCE.
         * Preserve discovery if an owner lock is still held. */
        if (dio_owner_busy()) {
            fprintf(stderr, "[wireless-runtime] owner remains; mDNS preserved for recovery\n");
            result = 1;
        } else {
            if (mdns > 0) {
                if (retire_mdns(&runner, ext_probe, &mdns, 3000,
                                &have_owned_sock, &owned_dev, &owned_ino,
                                &mdns_detached, &launched_from_absent, 1))
                    result = 1;
            } else {
                if (have_owned_sock)
                    cleanup_owned_stale_socket(&runner, ext_probe, &have_owned_sock, owned_dev, owned_ino);
                if (!have_owned_sock && launched_from_absent)
                    cleanup_after_absent_launch(&runner, ext_probe, &launched_from_absent,
                                                &have_owned_sock, &owned_dev, &owned_ino);
            }
            if (have_owned_sock || launched_from_absent)
                fprintf(stderr, "[wireless-runtime] warning: owned stale socket cleanup unresolved at shutdown\n");
        }
    }
finish:
    if (runner.stuck_worker > 0) (void)reaped(&runner.stuck_worker, &status);
    if (runner.shm) (void)munmap(runner.shm, sizeof(*runner.shm));
    close(lock);
    fprintf(stderr, "[wireless-runtime] exit=%d\n", result);
    return result;
}
