/* Host-only synthetic fixture. Never point these tests at an existing tree. */
#ifndef _QNX_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "transaction.h"
#include "digest.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define ROOT "hooks"
#define LIVE ROOT "/flag_atlas.rgba"
#define NEXT ROOT "/.atlas.next"
#define OLD0 ROOT "/.atlas.backup.0"
#define OLD1 ROOT "/.atlas.backup.1"
#define JOURNAL0 ROOT "/.atlas.journal.0"
#define JOURNAL1 ROOT "/.atlas.journal.1"
#define WRITE ROOT "/.atlas.writing"
#define LOCK ROOT "/.atlas.lock"
#define OFFSET 11
#define CUT 79

static int stop_after, count, full, interrupt_switch;
static int fail_sync, fail_on_switch, drop_rename, fail_cleanup;
static char hashes[3][65];
static unsigned char bytes[TX_BYTES];

void tx_test_point(const char *event)
{
    if (fail_on_switch && !strcmp(event, "switch")) fail_sync = 1;
    if ((interrupt_switch && !strcmp(event, "switch")) ||
        (stop_after && ++count == stop_after)) _exit(CUT);
}

int tx_test_full(void) { return full; }

int tx_test_fsync(int fd)
{
    if (fail_sync) { errno = EIO; return -1; }
    return fsync(fd);
}

int tx_test_unlink(const char *path)
{
    if (fail_cleanup && !strcmp(path, OLD1)) { errno = EIO; return -1; }
    return unlink(path);
}

int tx_test_rename(const char *from, const char *to)
{
    if (drop_rename && !strcmp(to, LIVE)) return 0;
    return rename(from, to);
}

static int exists(const char *name)
{
    struct stat st;
    if (!lstat(name, &st)) return 1;
    assert(errno == ENOENT);
    return 0;
}

static void reset(void)
{
    const char *names[] = { LIVE, NEXT, OLD0, OLD1, JOURNAL0, JOURNAL1, WRITE, LOCK };
    size_t i;
    for (i = 0; i < sizeof(names)/sizeof(names[0]); ++i)
        if (exists(names[i])) assert(!unlink(names[i]));
}

static void put(const char *path, const void *buf, size_t n, mode_t mode)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, mode);
    assert(fd >= 0);
    assert(write(fd, buf, n) == (ssize_t)n);
    assert(!close(fd));
}

static int sample(int version)
{
    int fd = open("package", O_RDWR | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0 && !unlink("package"));
    memset(bytes, 'A'+version, sizeof(bytes));
    assert(write(fd, "test offset", OFFSET) == OFFSET);
    assert(write(fd, bytes, sizeof(bytes)) == TX_BYTES);
    assert(write(fd, "footer", 6) == 6);
    return fd;
}

static void check_atlas(const char *name, int v, mode_t mode)
{
    int fd = open(name, O_RDONLY);
    char hash[65];
    struct stat st;
    assert(fd >= 0 && !fstat(fd, &st) && st.st_size == TX_BYTES);
    assert((st.st_mode & 07777) == mode);
    assert(!digest_fd(fd, 0, TX_BYTES, hash) && !strcmp(hashes[v], hash));
    assert(!close(fd));
}

static void alter(const char *name)
{
    int fd = open(name, O_WRONLY);
    assert(fd >= 0);
    assert(pwrite(fd, "!", 1, 0) == 1 && !close(fd));
}

static struct tx_state read_state(void)
{
    struct tx_state state;
    assert(!tx_open(ROOT, &state));
    return state;
}

static void blocked(void)
{
    struct tx_state state;
    assert(tx_open(ROOT, &state) < 0 && state.phase == TX_RECOVERY);
    assert(!state.version[0] && !state.hash[0] && !state.rollback);
    assert(tx_boot(ROOT, &state) < 0);
}

static void base(mode_t mode)
{
    reset();
    memset(bytes, 'A', sizeof(bytes));
    put(LIVE, bytes, sizeof(bytes), mode);
}

static void start(void)
{
    base(0644);
    assert(!tx_init(ROOT, "A", hashes[0]));
}

static int allow(void *context, int final)
{
    int *counter = context;
    if (counter) assert((*counter)++ == final);
    return 1;
}

static int install(struct tx_state *state, int v, int (*guard)(void *, int), void *arg)
{
    int fd = sample(v);
    int rc = tx_install(ROOT, state, fd, OFFSET, v == 1 ? "B" : "C", hashes[v], guard, arg);
    assert(lseek(fd, 0, SEEK_CUR) == OFFSET + TX_BYTES + 6);
    assert(!close(fd));
    return rc;
}

static void upgrade(int v)
{
    struct tx_state before = read_state(), pending;
    int seen = 0;
    assert(!install(&before, v, allow, &seen) && seen == 2);
    pending = read_state();
    assert(pending.phase == TX_RESTART && !pending.rollback);
    assert(!strcmp(pending.hash, hashes[v]));
    assert(tx_boot(ROOT, &before) < 0 && tx_rollback(ROOT, &pending, allow, NULL) < 0);
    assert(!tx_boot(ROOT, &pending));
    assert(tx_boot(ROOT, &pending) < 0);
}

static void workflow(void)
{
    struct tx_state a, b, c;
    int fd;
    start();
    a = read_state();
    assert(a.phase == TX_IDLE && !a.rollback && !a.history[0][0]);
    assert(tx_init(ROOT, "A", hashes[0]) < 0);
    assert(tx_rollback(ROOT, &a, allow, NULL) < 0);
    fd = sample(1);
    assert(tx_install(ROOT, &a, fd, -1, "B", hashes[1], allow, NULL) < 0);
    assert(tx_install(ROOT, &a, fd, OFFSET+7, "B", hashes[1], allow, NULL) < 0);
    assert(tx_install(ROOT, &a, fd, 0, "B", hashes[1], allow, NULL) < 0);
    assert(tx_install(ROOT, &a, fd, OFFSET, "../B", hashes[1], allow, NULL) < 0);
    assert(tx_install(ROOT, &a, fd, OFFSET, "A", hashes[1], allow, NULL) < 0);
    assert(tx_install(ROOT, &a, fd, OFFSET, "B", "bad", allow, NULL) < 0);
    assert(tx_install(ROOT, &a, fd, OFFSET, "B", hashes[2], allow, NULL) < 0);
    assert(!close(fd));
    assert(install(&a, 1, NULL, NULL) < 0);
    upgrade(1);
    b = read_state();
    assert(b.phase == TX_DONE && b.rollback && !strcmp(b.previous, "A"));
    assert(!strcmp(b.history[0], "installed A -> B") && !b.history[1][0]);
    check_atlas(OLD1, 0, 0600);
    assert(install(&a, 2, allow, NULL) < 0);
    upgrade(2);
    c = read_state();
    assert(c.phase == TX_DONE && c.rollback && !strcmp(c.previous, "B"));
    check_atlas(OLD0, 1, 0600);
    assert(!exists(OLD1));
    assert(!tx_rollback(ROOT, &c, allow, NULL));
    c = read_state();
    assert(c.phase == TX_RESTART && !c.rollback);
    assert(!tx_boot(ROOT, &c));
    c = read_state();
    assert(c.phase == TX_DONE && !c.rollback && !strcmp(c.version, "B"));
    assert(!strcmp(c.history[2], "rolled back C -> B"));
    assert(!exists(OLD0) && !exists(OLD1));
    assert(tx_rollback(ROOT, &c, allow, NULL) < 0);
    assert(install(&b, 2, allow, NULL) < 0);
    check_atlas(LIVE, 1, 0644);
    base(0600);
    assert(!tx_init(ROOT, "A", hashes[0]));
    upgrade(1);
    check_atlas(LIVE, 1, 0600);
}

enum fault { STOP, NOPOWER, FULL, STAGED, BACKUP, REPLACE, SWAP_LOCK, MALFORMED, LOCKED };
static int inject(void *context, int final)
{
    enum fault fault = *(enum fault *)context;
    if (fault == STOP) return 0;
    if (!final) return 1;
    switch (fault) {
        case STOP: abort();
        case NOPOWER: return 0;
        case FULL: full = 1; break;
        case STAGED: alter(NEXT); break;
        case BACKUP: alter(OLD0); break;
        case REPLACE: assert(!rename(ROOT, "detached") && !mkdir(ROOT, 0700)); break;
        case SWAP_LOCK: assert(!rename(LOCK, "detached.lock")); break;
        case MALFORMED: return 2;
        case LOCKED: {
            int status;
            pid_t pid = fork();
            assert(pid >= 0);
            if (!pid) { blocked(); _exit(0); }
            assert(waitpid(pid, &status, 0) == pid && status == 0);
            return 0;
        }
    }
    return 1;
}

static void faults(void)
{
    enum fault fault;
    struct tx_state before, state;
    start();
    upgrade(1);
    before = read_state();
    full = 1;
    assert(install(&before, 2, allow, NULL) < 0);
    full = 0;
    for (fault = STOP; fault <= LOCKED; ++fault) {
        before = read_state();
        assert(install(&before, 2, inject, &fault) < 0);
        full = 0;
        if (fault == REPLACE) assert(!rmdir(ROOT) && !rename("detached", ROOT));
        if (fault == SWAP_LOCK) assert(!rename("detached.lock", LOCK));
        state = read_state();
        assert(state.rollback && !strcmp(state.previous, "A") && !strcmp(state.version, "B"));
        check_atlas(LIVE, 1, 0644);
        check_atlas(OLD1, 0, 0600);
        assert(!exists(OLD0) && !exists(WRITE) && !exists(NEXT));
    }
    assert(state.history[3][0] && strstr(state.history[0], "interrupted"));
    fault = NOPOWER;
    assert(tx_rollback(ROOT, &state, inject, &fault) < 0);
    assert(read_state().rollback);
    alter(OLD1);
    blocked();
    assert(tx_rollback(ROOT, &state, allow, NULL) < 0);
    check_atlas(LIVE, 1, 0644);
}

static void io_errors(void)
{
    struct tx_state state;
    start();
    upgrade(1);
    state = read_state();
    fail_sync = 1;
    assert(install(&state, 2, allow, NULL) < 0);
    fail_sync = 0;
    check_atlas(LIVE, 1, 0644);
    state = read_state();
    drop_rename = 1;
    assert(install(&state, 2, allow, NULL) < 0);
    drop_rename = 0;
    check_atlas(LIVE, 1, 0644);
    state = read_state();
    fail_on_switch = 1;
    assert(install(&state, 2, allow, NULL) < 0);
    blocked();
    check_atlas(LIVE, 2, 0644);
    check_atlas(OLD0, 1, 0600);
    check_atlas(OLD1, 0, 0600);
    fail_on_switch = fail_sync = 0;
    state = read_state();
    assert(state.phase == TX_RESTART && !state.rollback);
    fail_cleanup = 1;
    assert(tx_boot(ROOT, &state) < 0);
    blocked();
    fail_cleanup = 0;
    state = read_state();
    assert(state.phase == TX_DONE && state.rollback);
    check_atlas(OLD0, 1, 0600);
    assert(!exists(OLD1));
}

static void damage(void)
{
    struct tx_state state;
    base(0644);
    blocked();
    assert(tx_init(ROOT, "A", hashes[1]) < 0);
    assert(!chmod(ROOT, 0755) && tx_init(ROOT, "A", hashes[0]) < 0);
    assert(!chmod(ROOT, 0700));
    assert(!symlink(ROOT, "alias") && tx_init("alias", "A", hashes[0]) < 0);
    assert(!unlink("alias"));
    start();
    assert(!link(LIVE, "alias"));
    blocked();
    assert(!unlink("alias"));
    assert(!symlink("flag_atlas.rgba", WRITE));
    blocked();
    assert(!unlink(WRITE));
    assert(!mkfifo(NEXT, 0600));
    blocked();
    assert(!unlink(NEXT));
    check_atlas(LIVE, 0, 0644);
    state = read_state();
    assert(!install(&state, 1, allow, NULL));
    state = read_state();
    alter(state.generation & 1 ? JOURNAL1 : JOURNAL0);
    state = read_state();
    assert(state.phase == TX_RESTART);
    assert(!tx_boot(ROOT, &state));
    state = read_state();
    alter(state.generation & 1 ? JOURNAL1 : JOURNAL0);
    assert(read_state().phase == TX_DONE);
    assert(!truncate(JOURNAL0, 0) && !truncate(JOURNAL1, 0));
    blocked();
    assert(tx_init(ROOT, "B", hashes[1]) < 0);
    check_atlas(OLD1, 0, 0600);
    start();
    state = read_state();
    assert(!install(&state, 1, allow, NULL));
    state = read_state();
    alter(LIVE);
    assert(tx_boot(ROOT, &state) < 0);
    blocked();
    check_atlas(OLD1, 0, 0600);
}

enum scenario { ENROLL, UPDATE, ROLLBACK, RECONCILE };
static int attempt(enum scenario scenario, struct tx_state *before, int cut)
{
    int status;
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        struct tx_state state;
        stop_after = cut;
        if (scenario == ENROLL) assert(!tx_init(ROOT, "A", hashes[0]));
        else if (scenario == RECONCILE) assert(!tx_open(ROOT, &state));
        else {
            if (scenario == UPDATE) assert(!install(before, 2, allow, NULL));
            else assert(!tx_rollback(ROOT, before, allow, NULL));
            state = read_state();
            assert(!tx_boot(ROOT, &state));
        }
        _exit(0);
    }
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status));
    assert(WEXITSTATUS(status) == 0 || WEXITSTATUS(status) == CUT);
    return WEXITSTATUS(status) == CUT;
}

static void interruptions(enum scenario scenario)
{
    const char *const labels[] = { "init", "update + boot", "rollback + boot", "recovery" };
    int cut, interrupted, target = scenario == ROLLBACK ? 0 : 2;
    for (cut = 1; cut < 256; ++cut) {
        struct tx_state before, state;
        if (scenario == ENROLL) base(0644);
        else {
            start();
            upgrade(1);
            before = read_state();
            if (scenario == RECONCILE) {
                interrupt_switch = 1;
                assert(attempt(UPDATE, &before, 0));
                interrupt_switch = 0;
            }
        }
        interrupted = attempt(scenario, &before, cut);
        if (scenario == ENROLL && !exists(JOURNAL1))
            assert(!tx_init(ROOT, "A", hashes[0]));
        state = read_state();
        assert(!exists(NEXT) && !exists(WRITE));
        if (scenario == ENROLL) {
            assert(state.phase == TX_IDLE && !state.rollback);
            check_atlas(LIVE, 0, 0644);
        } else if (!strcmp(state.version, "B")) {
            assert(interrupted && scenario != RECONCILE && state.phase != TX_RESTART);
            check_atlas(LIVE, 1, 0644);
            check_atlas(OLD1, 0, 0600);
            assert(state.rollback && !exists(OLD0));
        } else {
            assert(!strcmp(state.hash, hashes[target]));
            check_atlas(LIVE, target, 0644);
            if (state.phase == TX_RESTART) {
                assert(!state.rollback && (interrupted || scenario == RECONCILE));
                check_atlas(OLD0, 1, 0600);
                check_atlas(OLD1, 0, 0600);
                assert(!tx_boot(ROOT, &state));
                state = read_state();
            }
            assert(state.phase == TX_DONE && state.rollback == (target == 2));
            assert(!exists(OLD1) && exists(OLD0) == (target == 2));
        }
        if (!interrupted) break;
    }
    assert(cut > 3 && cut < 256);
    printf("%s: %d cuts and uninterrupted control passed\n", labels[scenario], cut-1);
}

int main(void)
{
    char dir[] = "/private/tmp/atlas-check-XXXXXX";
    int i;
    assert(mkdtemp(dir) && !chdir(dir) && !mkdir(ROOT, 0700));
    umask(0022);
    put(ROOT "/settings", "keep", 4, 0600);
    for (i = 0; i < 3; ++i) {
        memset(bytes, 'A'+i, sizeof(bytes));
        digest_bytes(bytes, sizeof(bytes), hashes[i]);
    }
    workflow();
    faults();
    io_errors();
    damage();
    puts("workflow, guards, space, I/O errors, storage and corruption checks passed");
    for (i = ENROLL; i <= RECONCILE; i++) interruptions((enum scenario)i);
    reset();
    i = open(ROOT "/settings", O_RDONLY);
    assert(i >= 0 && read(i, bytes, 5) == 4 && !memcmp(bytes, "keep", 4) && !close(i));
    assert(!unlink(ROOT "/settings") && !rmdir(ROOT) && !chdir("/") && !rmdir(dir));
    return 0;
}
