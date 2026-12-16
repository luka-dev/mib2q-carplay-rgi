/* Native QNX 6.5 ARMv7 QEMU fault suite for wireless_runtime's built-in
 * fork-isolated UDS DaemonVersion probe, QNX LOCAL_PEEREID ownership checks,
 * QNX4 fcntl lock semantics, and SI-mode recovery against real stock MU1316
 * mdnsd, libdns_sd.so.1, and io-pkt-v6-hc. */
#ifndef _QNX_SOURCE
#define _QNX_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define ROOT "/ramdisk/"
#define RUN_DIR "/var/run/mdnsd"
#define MDNS_SOCK "/var/run/mdnsd/mdnsd"
#define MARKER "/ramdisk/var/run/managed"
#define OWNER_LOCK "/ramdisk/var/run/.carplay_dio_owner.lock"
#define PRIO_LOCK "/ramdisk/var/run/.carplay_dio_wired_priority.lock"
#define RT_LOCK "/ramdisk/var/run/.carplay_mdns_runtime.lock"
#define DAEMON_PID "/ramdisk/var/run/daemon.pid"

static volatile sig_atomic_t child_stop;
static const char *current_case = "init";

static void on_term(int signo)
{
    (void)signo;
    child_stop = 1;
}

static void pause_ms(int ms)
{
    struct timespec t = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&t, NULL);
}

static uint64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

static void req(int cond, const char *what)
{
    if (!cond) {
        fprintf(stderr, "[runtime-uds-qemu] FAIL %s: %s (errno=%d %s)\n",
                current_case, what, errno, strerror(errno));
        fflush(stderr);
        exit(1);
    }
}

static int alive(pid_t pid)
{
    return pid > 1 && (kill(pid, 0) == 0 || errno != ESRCH);
}

static int wait_exit(pid_t pid, int ms)
{
    int st = 0;
    uint64_t end = now_ms() + (uint64_t)ms;
    while (now_ms() < end) {
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid)
            return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
        if (r < 0 && errno != EINTR)
            return -2;
        pause_ms(20);
    }
    return -1;
}

static int read_marker(pid_t *owner, pid_t *mdns)
{
    *owner = -1;
    *mdns = -1;
    FILE *f = fopen(MARKER, "r");
    if (!f)
        return 0;
    long a = -1, b = -1;
    int n = fscanf(f, "%ld %ld", &a, &b);
    fclose(f);
    if (n >= 1)
        *owner = (pid_t)a;
    if (n >= 2)
        *mdns = (pid_t)b;
    return n;
}

static pid_t read_daemon_pid(void)
{
    FILE *f = fopen(DAEMON_PID, "r");
    if (!f)
        return -1;
    long a = -1;
    if (fscanf(f, "%ld", &a) != 1)
        a = -1;
    fclose(f);
    return (pid_t)a;
}

static int acquire_wrlck(const char *path)
{
    int fd = open(path, O_RDWR | O_CREAT, 0600);
    req(fd >= 0, "open lock file");
    struct flock fl;
    memset(&fl, 0, sizeof(fl));
    fl.l_type = F_WRLCK;
    fl.l_whence = SEEK_SET;
    req(fcntl(fd, F_SETLK, &fl) == 0, "acquire QNX4 F_WRLCK");
    return fd;
}

static int lock_is_free(const char *path)
{
    int fd = open(path, O_RDWR);
    if (fd < 0)
        return errno == ENOENT;
    struct flock fl;
    memset(&fl, 0, sizeof(fl));
    fl.l_type = F_WRLCK;
    fl.l_whence = SEEK_SET;
    int ok = (fcntl(fd, F_GETLK, &fl) == 0 && fl.l_type == F_UNLCK);
    close(fd);
    return ok;
}

static int run_check_lock(void)
{
    pid_t p = fork();
    req(p >= 0, "fork --check-lock");
    if (p == 0) {
        setenv("CP_MDNS_LOCK", RT_LOCK, 1);
        execl(ROOT "wireless_runtime", "wireless_runtime", "--check-lock", (char *)NULL);
        _exit(127);
    }
    int rc = wait_exit(p, 3000);
    if (rc == -1) {
        kill(p, SIGKILL);
        (void)wait_exit(p, 1000);
        return 124;
    }
    return rc;
}

static int run_stock_probe(void)
{
    pid_t p = fork();
    req(p >= 0, "fork mdns_probe");
    if (p == 0) {
        execl(ROOT "mdns_probe", "mdns_probe", (char *)NULL);
        _exit(127);
    }
    int rc = wait_exit(p, 3000);
    if (rc == -1) {
        kill(p, SIGKILL);
        (void)wait_exit(p, 1000);
        return 124;
    }
    return rc;
}

static pid_t query_peereid_pid(void)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    addr.sun_len = sizeof(addr);
    strcpy(addr.sun_path, MDNS_SOCK);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    struct unpcbid cred;
    socklen_t clen = sizeof(cred);
    memset(&cred, 0, sizeof(cred));
    pid_t pid = (getsockopt(fd, 0, LOCAL_PEEREID, &cred, &clen) == 0 &&
                 clen >= (socklen_t)sizeof(cred))
                    ? cred.unp_pid
                    : -1;
    close(fd);
    return pid;
}

static pid_t start_stock_mdnsd(void)
{
    (void)mkdir(RUN_DIR, 0755);
    pid_t p = fork();
    req(p >= 0, "fork stock mdnsd");
    if (p == 0) {
        unsetenv("LD_PRELOAD");
        execl(ROOT "mdnsd", "mdnsd", "-f", (char *)NULL);
        _exit(127);
    }
    uint64_t end = now_ms() + 6000u;
    while (now_ms() < end) {
        if (run_stock_probe() == 0)
            return p;
        pause_ms(50);
    }
    req(0, "stock mdnsd became ready");
    return -1;
}

static pid_t start_foreign_responder(void)
{
    (void)mkdir(RUN_DIR, 0755);
    pid_t p = fork();
    req(p >= 0, "fork foreign responder");
    if (p == 0) {
        signal(SIGTERM, on_term);
        (void)unlink(MDNS_SOCK);
        int s = socket(AF_UNIX, SOCK_STREAM, 0);
        if (s < 0)
            _exit(2);
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        addr.sun_len = sizeof(addr);
        strcpy(addr.sun_path, MDNS_SOCK);
        if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(s, 8) != 0)
            _exit(3);
        int fl = fcntl(s, F_GETFL, 0);
        if (fl >= 0)
            (void)fcntl(s, F_SETFL, fl | O_NONBLOCK);
        const uint8_t reply[12] = { 0, 0, 0, 0, 0, 0, 0, 4, 0, 0x5f, 0x6e, 0x16 };
        while (!child_stop) {
            int c = accept(s, NULL, NULL);
            if (c < 0) {
                pause_ms(10);
                continue;
            }
            uint8_t buf[42];
            size_t got = 0;
            uint64_t end = now_ms() + 500u;
            while (got < sizeof(buf) && now_ms() < end) {
                ssize_t n = read(c, buf + got, sizeof(buf) - got);
                if (n > 0)
                    got += (size_t)n;
                else
                    break;
            }
            if (got == sizeof(buf))
                (void)write(c, reply, sizeof(reply));
            close(c);
        }
        close(s);
        _exit(0);
    }
    return p;
}

struct rt_opts {
    int si_mode;
    int ignore_sigchld;
    int probe_ms;
    int health_ms;
    int ipc_health_ms;
    int timeout_limit;
    int ready_ms;
};

static struct rt_opts default_opts(int si_mode)
{
    struct rt_opts o;
    o.si_mode = si_mode;
    o.ignore_sigchld = 0;
    o.probe_ms = 400;
    o.health_ms = 200;
    o.ipc_health_ms = 200;
    o.timeout_limit = 3;
    o.ready_ms = 6000;
    return o;
}

static pid_t start_runtime_opts(struct rt_opts o)
{
    char buf[32];
    (void)unlink(DAEMON_PID);
    pid_t p = fork();
    req(p >= 0, "fork wireless_runtime");
    if (p == 0) {
        if (o.ignore_sigchld)
            signal(SIGCHLD, SIG_IGN);
        if (o.si_mode)
            setenv("CP_SI_CONTROL", "/tmp/si.sock", 1);
        else
            unsetenv("CP_SI_CONTROL");
        setenv("CP_MDNS_BINARY", ROOT "mdnsd", 1);
        setenv("CP_MDNS_LOCK", RT_LOCK, 1);
        setenv("CP_MDNS_MARKER", MARKER, 1);
        setenv("CARPLAY_DIO_OWNER_LOCK", OWNER_LOCK, 1);
        setenv("CARPLAY_DIO_WIRED_PRIORITY_LOCK", PRIO_LOCK, 1);
        snprintf(buf, sizeof(buf), "%d", o.probe_ms);
        setenv("CP_MDNS_PROBE_MS", buf, 1);
        snprintf(buf, sizeof(buf), "%d", o.health_ms);
        setenv("CP_MDNS_HEALTH_MS", buf, 1);
        snprintf(buf, sizeof(buf), "%d", o.ipc_health_ms);
        setenv("CP_MDNS_IPC_HEALTH_MS", buf, 1);
        snprintf(buf, sizeof(buf), "%d", o.ready_ms);
        setenv("CP_MDNS_READY_MS", buf, 1);
        snprintf(buf, sizeof(buf), "%d", o.timeout_limit);
        setenv("CP_MDNS_PROBE_TIMEOUT_LIMIT", buf, 1);
        setenv("CP_RUNTIME_STOP_MS", "3000", 1);
        unsetenv("CP_MDNS_PROBE");
        unsetenv("CP_MDNS_PRELOAD");
        setenv("RUNTIME_UDS_QEMU_DAEMON", "1", 1);
        execl(ROOT "wireless_runtime", "wireless_runtime", ROOT "idle_daemon", (char *)NULL);
        _exit(127);
    }
    return p;
}

static pid_t start_runtime(int si_mode)
{
    return start_runtime_opts(default_opts(si_mode));
}

static void await_owned(pid_t rt, pid_t *mdns_out, pid_t *dpid_out, int ms)
{
    pid_t m1 = -1, m2 = -1, dp = -1;
    uint64_t end = now_ms() + (uint64_t)ms;
    while (now_ms() < end) {
        if (read_marker(&m1, &m2) == 2 && m1 == rt && m2 > 1 &&
            (dp = read_daemon_pid()) > 1 && alive(dp)) {
            if (mdns_out)
                *mdns_out = m2;
            if (dpid_out)
                *dpid_out = dp;
            return;
        }
        pause_ms(40);
    }
    req(0, "await owned mdnsd + daemon");
}

static pid_t await_mdns_change(pid_t rt, pid_t old_mdns, int ms)
{
    pid_t m1 = -1, m2 = -1;
    uint64_t end = now_ms() + (uint64_t)ms;
    while (now_ms() < end) {
        if (read_marker(&m1, &m2) == 2 && m1 == rt && m2 > 1 && m2 != old_mdns)
            return m2;
        pause_ms(40);
    }
    req(0, "await respawned mdnsd pid");
    return -1;
}

static void ensure_clean(const char *name)
{
    current_case = name;
    struct stat st;
    req(lstat(MDNS_SOCK, &st) != 0 && errno == ENOENT, "socket absent before case");
    req(lock_is_free(RT_LOCK), "runtime lock free before case");
    req(lock_is_free(OWNER_LOCK), "owner lock free before case");
    req(lock_is_free(PRIO_LOCK), "priority lock free before case");
}

static void pass(const char *detail)
{
    if (detail && *detail)
        printf("[runtime-uds-qemu] PASS %s (%s)\n", current_case, detail);
    else
        printf("[runtime-uds-qemu] PASS %s\n", current_case);
    fflush(stdout);
}

static int daemon_main(void)
{
    signal(SIGTERM, on_term);
    FILE *f = fopen(DAEMON_PID, "w");
    if (!f)
        return 2;
    fprintf(f, "%ld\n", (long)getpid());
    fclose(f);
    while (!child_stop)
        pause_ms(20);
    return 0;
}

static void stage_binaries(void)
{
    const char *bins[] = { "idle_daemon", "mdnsd", "wireless_runtime", "mdns_probe" };
    (void)mkdir("/ramdisk/var", 0755);
    (void)mkdir("/ramdisk/var/run", 0755);
    for (size_t i = 0; i < sizeof(bins) / sizeof(bins[0]); ++i) {
        char src[64], dst[64], buf[8192];
        snprintf(src, sizeof(src), "/proc/boot/%s", bins[i]);
        snprintf(dst, sizeof(dst), ROOT "%s", bins[i]);
        int s = open(src, O_RDONLY);
        int d = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0755);
        req(s >= 0 && d >= 0, "stage binary onto QNX4 /ramdisk");
        ssize_t n;
        while ((n = read(s, buf, sizeof(buf))) > 0)
            req(write(d, buf, (size_t)n) == n, "write staged binary");
        req(n == 0, "read staged binary");
        close(s);
        close(d);
    }
}

int main(void)
{
    if (getenv("RUNTIME_UDS_QEMU_DAEMON"))
        return daemon_main();

    char msg[160];
    struct stat st, st2;
    pid_t rt, m1, m2, m3, dpid, cm1, cm2;

    puts("[runtime-uds-qemu] begin");
    fflush(stdout);
    stage_binaries();

    /* 1. Startup with CP_MDNS_PROBE unset, run-dir creation, LOCAL_PEEREID,
     *    and QNX4 F_SETLK persistence across fork-without-exec UDS workers. */
    (void)rmdir(RUN_DIR);
    ensure_clean("01_uds_startup_peereid_lock");
    rt = start_runtime(1);
    await_owned(rt, &m1, &dpid, 8000);
    req(lstat(MDNS_SOCK, &st) == 0 && S_ISSOCK(st.st_mode), "lstat S_ISSOCK");
    req(run_stock_probe() == 0, "stock libdns_sd probe == 0");
    req(query_peereid_pid() == m1, "LOCAL_PEEREID matches real mdnsd pid");
    pause_ms(700);
    req(run_check_lock() == 75, "--check-lock == 75 after UDS worker forks");
    snprintf(msg, sizeof(msg), "rt=%ld mdns=%ld ino=%llu",
             (long)rt, (long)m1, (unsigned long long)st.st_ino);
    pass(msg);

    /* 2. Transient SIGSTOP shorter than probe_timeout_limit recovers in place. */
    current_case = "02_si_transient_sigstop_recovery";
    req(kill(m1, SIGSTOP) == 0, "SIGSTOP m1");
    pause_ms(550); /* 1 probe timeout (< limit=3) */
    req(kill(m1, SIGCONT) == 0, "SIGCONT m1");
    pause_ms(700);
    req(read_marker(&cm1, &cm2) == 2 && cm2 == m1, "mdnsd kept same pid after transient pause");
    req(read_daemon_pid() == dpid && alive(dpid), "daemon unchanged");
    req(run_stock_probe() == 0, "stock probe healthy after SIGCONT");
    pass("in-place");

    /* 3. Active-session deferral (OWNER_LOCK held) + idle respawn on release. */
    current_case = "03_si_active_session_defer_and_respawn";
    int ofd = acquire_wrlck(OWNER_LOCK);
    req(kill(m1, SIGSTOP) == 0, "SIGSTOP m1");
    pause_ms(2600);
    req(alive(rt) && alive(dpid) && alive(m1), "all kept alive while owner lock held");
    req(read_marker(&cm1, &cm2) == 2 && cm2 == m1, "marker unchanged while deferred");
    close(ofd);
    m2 = await_mdns_change(rt, m1, 10000);
    req(alive(rt) && alive(dpid) && read_daemon_pid() == dpid, "daemon retained across respawn");
    req(run_stock_probe() == 0 && query_peereid_pid() == m2, "respawned mdnsd healthy + peereid");
    req(lock_is_free(PRIO_LOCK), "priority lock released after idle restart");
    snprintf(msg, sizeof(msg), "%ld->%ld", (long)m1, (long)m2);
    pass(msg);

    /* 4. Priority-lock contention alone (without OWNER_LOCK) defers idle restart. */
    current_case = "04_si_priority_lock_defers_restart";
    int pfd = acquire_wrlck(PRIO_LOCK);
    req(kill(m2, SIGSTOP) == 0, "SIGSTOP m2");
    pause_ms(2600);
    req(alive(rt) && alive(dpid) && alive(m2), "kept alive while priority lock held");
    req(read_marker(&cm1, &cm2) == 2 && cm2 == m2, "marker unchanged while priority busy");
    close(pfd);
    m3 = await_mdns_change(rt, m2, 10000);
    req(alive(rt) && alive(dpid) && read_daemon_pid() == dpid, "daemon retained");
    req(run_stock_probe() == 0, "respawned mdnsd healthy after priority release");
    req(lock_is_free(PRIO_LOCK), "priority lock released");
    snprintf(msg, sizeof(msg), "%ld->%ld", (long)m2, (long)m3);
    pass(msg);

    /* 5. Spontaneous SIGKILL of real mdnsd in SI mode cleans stale socket & respawns. */
    current_case = "05_si_sigkill_stale_cleanup_respawn";
    req(kill(m3, SIGKILL) == 0, "SIGKILL m3");
    m1 = await_mdns_change(rt, m3, 10000);
    req(alive(rt) && alive(dpid) && read_daemon_pid() == dpid, "daemon retained");
    req(run_stock_probe() == 0, "respawned mdnsd healthy");
    snprintf(msg, sizeof(msg), "%ld->%ld", (long)m3, (long)m1);
    pass(msg);

    /* 6. Orphaned live mdnsd (socket unlinked while process remains alive) in SI mode. */
    current_case = "06_si_orphaned_mdnsd_unlink_respawn";
    req(unlink(MDNS_SOCK) == 0, "unlink active socket");
    m2 = await_mdns_change(rt, m1, 10000);
    req(!alive(m1), "orphaned mdnsd retired");
    req(alive(rt) && alive(dpid) && read_daemon_pid() == dpid, "daemon retained");
    req(run_stock_probe() == 0 && query_peereid_pid() == m2, "replacement healthy");
    snprintf(msg, sizeof(msg), "%ld->%ld", (long)m1, (long)m2);
    pass(msg);

    /* 7. Forced SI shutdown while mdnsd is SIGSTOPped removes stale socket; relaunch works. */
    current_case = "07_si_forced_shutdown_cleanup";
    req(kill(m2, SIGSTOP) == 0, "SIGSTOP m2");
    req(kill(rt, SIGTERM) == 0, "SIGTERM rt");
    req(wait_exit(rt, 8000) == 0, "forced SI shutdown exit == 0");
    req(lstat(MDNS_SOCK, &st) != 0 && errno == ENOENT, "stale socket removed");
    req(lstat(MARKER, &st) != 0 && errno == ENOENT, "marker cleared");
    rt = start_runtime(1);
    await_owned(rt, &m1, &dpid, 8000);
    req(run_stock_probe() == 0, "fresh relaunch healthy");
    req(kill(rt, SIGTERM) == 0 && wait_exit(rt, 6000) == 0, "clean stop");
    pass("cleanup+relaunch");

    /* 8. Foreign stale socket AND non-socket regular file fail closed without unlink. */
    ensure_clean("08_foreign_stale_and_regular_file_refused");
    int sfd = socket(AF_UNIX, SOCK_STREAM, 0);
    req(sfd >= 0, "socket");
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    addr.sun_len = sizeof(addr);
    strcpy(addr.sun_path, MDNS_SOCK);
    req(bind(sfd, (struct sockaddr *)&addr, sizeof(addr)) == 0, "bind foreign stale");
    close(sfd);
    req(lstat(MDNS_SOCK, &st) == 0 && S_ISSOCK(st.st_mode), "stat foreign stale");
    rt = start_runtime(1);
    req(wait_exit(rt, 4000) == 1, "foreign stale refused exit == 1");
    req(lstat(MDNS_SOCK, &st2) == 0 && st2.st_ino == st.st_ino, "foreign stale preserved");
    req(unlink(MDNS_SOCK) == 0, "remove test foreign stale");

    int rfd = open(MDNS_SOCK, O_WRONLY | O_CREAT | O_EXCL, 0600);
    req(rfd >= 0, "create regular file at socket path");
    close(rfd);
    req(lstat(MDNS_SOCK, &st) == 0 && S_ISREG(st.st_mode), "stat regular file");
    rt = start_runtime(1);
    req(wait_exit(rt, 4000) == 1, "regular file refused exit == 1");
    req(lstat(MDNS_SOCK, &st2) == 0 && st2.st_ino == st.st_ino, "regular file preserved");
    req(unlink(MDNS_SOCK) == 0, "remove test regular file");
    pass("both preserved");

    /* 9a. Atomic foreign replacement detected by LOCAL_PEEREID on the IPC tick
     *     even when QNX4 + io-pkt immediately reuses (st_dev, st_ino); marker
     *     drops line 2, detached mdnsd is SIGKILLed on SIGTERM, foreign preserved. */
    ensure_clean("09_foreign_replacement_ipc_preserved");
    rt = start_runtime(1);
    await_owned(rt, &m1, &dpid, 8000);
    req(lstat(MDNS_SOCK, &st) == 0, "stat owned");
    pid_t foreign = start_foreign_responder();
    uint64_t t0 = now_ms();
    int dropped = 0;
    while (now_ms() < t0 + 6000u) {
        if (read_marker(&cm1, &cm2) == 1 && cm1 == rt) {
            dropped = 1;
            break;
        }
        pause_ms(40);
    }
    uint64_t detect_ms = now_ms() - t0;
    req(dropped, "marker dropped line 2 on foreign swap");
    req(lstat(MDNS_SOCK, &st2) == 0 && S_ISSOCK(st2.st_mode), "stat foreign");
    req(query_peereid_pid() == foreign, "LOCAL_PEEREID matches foreign");
    req(kill(rt, SIGTERM) == 0 && wait_exit(rt, 6000) == 0, "runtime clean exit == 0");
    req(!alive(m1), "detached real mdnsd SIGKILLed");
    struct stat st_after;
    req(lstat(MDNS_SOCK, &st_after) == 0 && st_after.st_ino == st2.st_ino, "foreign socket preserved");
    req(run_stock_probe() == 0, "stock probe talks to preserved foreign");
    kill(foreign, SIGTERM);
    (void)wait_exit(foreign, 3000);
    (void)unlink(MDNS_SOCK);
    snprintf(msg, sizeof(msg), "detect=%llums ino %llu->%llu",
             (unsigned long long)detect_ms, (unsigned long long)st.st_ino, (unsigned long long)st2.st_ino);
    pass(msg);

    /* 9b. Foreign replacement inside a long ipc_health_ms window where QNX4 +
     *     io-pkt reuses (st_dev, st_ino) so lstat-only health has not yet seen
     *     the swap: immediate SIGTERM must still rely on retire_mdns()
     *     UDS_OP_IDENT (LOCAL_PEEREID) to SIGKILL detached mdnsd safely. */
    ensure_clean("10_foreign_swap_reused_ino_immediate_sigterm");
    struct rt_opts slow_ipc = default_opts(1);
    slow_ipc.health_ms = 200;
    slow_ipc.ipc_health_ms = 8000;
    rt = start_runtime_opts(slow_ipc);
    await_owned(rt, &m1, &dpid, 8000);
    req(lstat(MDNS_SOCK, &st) == 0, "stat owned");
    foreign = start_foreign_responder();
    t0 = now_ms();
    while (now_ms() < t0 + 3000u && query_peereid_pid() != foreign)
        pause_ms(20);
    req(query_peereid_pid() == foreign, "foreign responder bound");
    pause_ms(500); /* allow >=2 UDS_OP_STAT ticks (still far before ipc_health_ms=8000) */
    req(lstat(MDNS_SOCK, &st2) == 0 && S_ISSOCK(st2.st_mode), "stat foreign");
    req(kill(rt, SIGTERM) == 0 && wait_exit(rt, 6000) == 0, "runtime clean exit == 0");
    req(!alive(m1), "detached real mdnsd SIGKILLed via retire_mdns UDS_OP_IDENT");
    req(lstat(MDNS_SOCK, &st_after) == 0 && st_after.st_ino == st2.st_ino, "foreign socket preserved");
    req(run_stock_probe() == 0, "stock probe talks to preserved foreign");
    kill(foreign, SIGTERM);
    (void)wait_exit(foreign, 3000);
    (void)unlink(MDNS_SOCK);
    snprintf(msg, sizeof(msg), "ino %llu->%llu",
             (unsigned long long)st.st_ino, (unsigned long long)st2.st_ino);
    pass(msg);

    /* 11. Inherited SIGCHLD=SIG_IGN must not make absent/failed probes read as ready. */
    ensure_clean("11_inherited_sigchld_ign");
    struct rt_opts ign = default_opts(1);
    ign.ignore_sigchld = 1;
    rt = start_runtime_opts(ign);
    await_owned(rt, &m1, &dpid, 8000);
    req(run_stock_probe() == 0 && query_peereid_pid() == m1, "mdnsd actually launched under SIG_IGN");
    req(kill(rt, SIGTERM) == 0 && wait_exit(rt, 6000) == 0, "clean stop");
    pass("reset to SIG_DFL");

    /* 12. External real mdnsd adoption & preservation, plus hung external fails closed. */
    ensure_clean("12_external_adoption_and_hung_refusal");
    pid_t ext = start_stock_mdnsd();
    rt = start_runtime(1);
    uint64_t end = now_ms() + 6000u;
    int adopted = 0;
    while (now_ms() < end) {
        if (read_marker(&cm1, &cm2) == 1 && cm1 == rt && (dpid = read_daemon_pid()) > 1 && alive(dpid)) {
            adopted = 1;
            break;
        }
        pause_ms(40);
    }
    req(adopted, "adopted external with 1-line marker");
    req(query_peereid_pid() == ext, "no duplicate mdnsd started");
    req(kill(rt, SIGTERM) == 0 && wait_exit(rt, 6000) == 0, "adopted stop exit == 0");
    req(alive(ext) && run_stock_probe() == 0, "external preserved");

    req(kill(ext, SIGSTOP) == 0, "SIGSTOP external");
    rt = start_runtime(0);
    req(wait_exit(rt, 4000) == 1, "hung external refused exit == 1");
    req(read_daemon_pid() < 0 && alive(ext), "no daemon started, external untouched");
    req(kill(ext, SIGCONT) == 0, "SIGCONT external");
    end = now_ms() + 4000u;
    while (now_ms() < end && run_stock_probe() != 0)
        pause_ms(50);
    req(run_stock_probe() == 0, "external recovered after SIGCONT");
    req(kill(ext, SIGTERM) == 0 && wait_exit(ext, 5000) >= 0, "stop external");
    pass("adopt+hung-refuse");

    /* 13. Non-SI SIGKILL of real mdnsd exits 1 and removes own stale socket. */
    ensure_clean("13_non_si_sigkill_cleanup");
    rt = start_runtime(0);
    await_owned(rt, &m1, &dpid, 8000);
    req(kill(m1, SIGKILL) == 0, "SIGKILL m1");
    req(wait_exit(rt, 8000) == 1, "non-SI exit == 1");
    req(!alive(dpid), "non-SI inner stopped");
    req(lstat(MDNS_SOCK, &st) != 0 && errno == ENOENT, "non-SI stale socket removed");
    pass("cleaned");

    /* 14. Non-SI forced shutdown (SIGSTOP mdnsd + SIGTERM) cleans stale socket; relaunch ok. */
    ensure_clean("14_non_si_forced_shutdown_cleanup");
    rt = start_runtime(0);
    await_owned(rt, &m1, &dpid, 8000);
    req(kill(m1, SIGSTOP) == 0, "SIGSTOP m1");
    req(kill(rt, SIGTERM) == 0 && wait_exit(rt, 8000) == 0, "non-SI forced shutdown exit == 0");
    req(lstat(MDNS_SOCK, &st) != 0 && errno == ENOENT, "stale socket removed");
    rt = start_runtime(0);
    await_owned(rt, &m1, &dpid, 8000);
    req(run_stock_probe() == 0, "relaunch healthy");
    pass("cleanup+relaunch");

    /* 15. Non-SI SIGTERM with OWNER_LOCK held preserves mdnsd and exits 1. */
    current_case = "15_non_si_busy_owner_preserves_mdns";
    ofd = acquire_wrlck(OWNER_LOCK);
    req(kill(rt, SIGTERM) == 0 && wait_exit(rt, 6000) == 1, "busy owner exit == 1");
    req(!alive(dpid) && alive(m1) && run_stock_probe() == 0, "inner stopped, mdnsd preserved");
    close(ofd);
    req(kill(m1, SIGTERM) == 0, "stop preserved mdnsd");
    end = now_ms() + 5000u;
    while (now_ms() < end && alive(m1))
        pause_ms(40);
    req(!alive(m1), "preserved mdnsd exited");
    req(lstat(MDNS_SOCK, &st) != 0 && errno == ENOENT, "final socket absent");
    pass("preserved");

    puts("[runtime-uds-qemu] ALL 15 NATIVE QNX UDS CASES PASSED");
    fflush(stdout);
    return 0;
}
