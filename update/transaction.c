#ifndef _QNX_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "transaction.h"
#include "digest.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

/* QNX 6.5 has no *at API. The executor exclusively owns this directory
 * under a trusted parent. Recheck path identity even on older libc builds. */
#ifndef O_NOFOLLOW
#define O_NOFOLLOW 0
#endif
#ifndef O_DIRECTORY
#define O_DIRECTORY 0
#endif

#ifdef TX_TEST
extern void tx_test_point(const char *event);
extern int tx_test_full(void);
extern int tx_test_fsync(int fd);
extern int tx_test_unlink(const char *path);
extern int tx_test_rename(const char *from, const char *to);
#define fsync tx_test_fsync
#define unlink tx_test_unlink
#define rename tx_test_rename
#define POINT(event) tx_test_point(event)
#else
#define POINT(event) ((void)0)
#endif

enum item { ROOT, LOCK, LIVE, WRITE, STAGE, BACK0, BACK1, SLOT0, SLOT1, COUNT };
static const char *const names[COUNT] = {
    "", ".atlas.lock", "flag_atlas.rgba", ".atlas.writing", ".atlas.next",
    ".atlas.backup.0", ".atlas.backup.1", ".atlas.journal.0", ".atlas.journal.1"
};

struct store {
    int root, lock;
    struct stat identity;
    char path[COUNT][1024];
};

static int same(const struct stat *a, const struct stat *b)
{
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino;
}

static int owned(const struct stat *st, mode_t mode)
{
    return st->st_uid == geteuid() && (st->st_mode & 07777) == mode;
}

static int pinned(struct store *s)
{
    struct stat st, lock;
    if (s->lock >= 0 && (fstat(s->lock, &lock) || lstat(s->path[LOCK], &st) ||
        !same(&lock, &st) || !owned(&st, 0600) || st.st_nlink != 1 || st.st_size))
        return 0;
    return lstat(s->path[ROOT], &st) == 0 && same(&s->identity, &st) &&
           S_ISDIR(st.st_mode) && owned(&st, 0700);
}

/* 1 present and safe, 0 absent, -1 ambiguous. Never follow aliases. */
static int inspect(struct store *s, int id, struct stat *st)
{
    if (!pinned(s)) return -1;
    if (lstat(s->path[id], st)) return errno == ENOENT ? 0 : -1;
    if (!S_ISREG(st->st_mode) || st->st_nlink != 1 ||
        st->st_dev != s->identity.st_dev || st->st_gid != s->identity.st_gid)
        return -1;
    if (owned(st, 0600) || ((id == LIVE || id == STAGE) && owned(st, 0644))) return 1;
    return -1;
}

static int file(struct store *s, int id, int flags)
{
    struct stat before, after, actual;
    int create = flags & O_CREAT;
    int fd;
    if (inspect(s, id, &before) != (create ? 0 : 1)) return -1;
    fd = open(s->path[id], flags | O_NONBLOCK | O_NOFOLLOW, 0600);
    if (fd < 0) return -1;
    if (create) POINT("create");
    if (fstat(fd, &actual) || inspect(s, id, &after) != 1 ||
        !same(&actual, &after) || (!create && !same(&before, &after))) {
        close(fd);
        return -1;
    }
    return fd;
}

static int finish(struct store *s, int rc)
{
    if (s->lock >= 0 && close(s->lock)) rc = -1;
    if (s->root >= 0 && close(s->root)) rc = -1;
    return rc;
}

static int begin(struct store *s, const char *dir, int init)
{
    struct flock lock;
    struct stat st;
    const char *leaf;
    int i, n, flags = O_RDWR;
    s->root = s->lock = -1;
    if (!dir || !*dir) return -1;
    leaf = strrchr(dir, '/');
    if ((leaf && (!leaf[1] || !strcmp(leaf, "/.") || !strcmp(leaf, "/.."))) ||
        strstr(dir, "/./") || strstr(dir, "/../") || !strcmp(dir, ".."))
        return -1;
    for (i = 0; i < COUNT; i++) {
        n = snprintf(s->path[i], sizeof(s->path[i]), "%s%s%s", dir, i ? "/" : "", names[i]);
        if (n <= 0 || (size_t)n >= sizeof(s->path[i])) return -1;
    }
    if (lstat(dir, &s->identity) || !pinned(s)) return -1;
    s->root = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_NONBLOCK);
    if (s->root < 0 || fstat(s->root, &st) || !same(&s->identity, &st)) return finish(s, -1);
    if (init && inspect(s, LOCK, &st) == 0) {
        for (i = WRITE; i < COUNT; i++)
            if (inspect(s, i, &st) != 0) return finish(s, -1);
        flags |= O_CREAT | O_EXCL;
    }
    s->lock = file(s, LOCK, flags);
    memset(&lock, 0, sizeof(lock));
    lock.l_type = F_WRLCK;
    lock.l_whence = SEEK_SET;
    if (s->lock < 0 || fstat(s->lock, &st) || st.st_size ||
        fcntl(s->lock, F_SETLK, &lock) < 0) return finish(s, -1);
    return 0;
}

static int flush(int fd)
{
    if (fsync(fd)) return -1;
    POINT("fsync");
#ifdef F_FULLFSYNC
    if (fcntl(fd, F_FULLFSYNC) < 0) return -1;
    POINT("fullsync");
#endif
    return 0;
}

static int space(struct store *s, int copies)
{
    struct statvfs v;
    uint64_t b, blocks;
#ifdef TX_TEST
    if (tx_test_full()) return -1;
#endif
    if (fstatvfs(s->root, &v)) return -1;
    b = v.f_frsize ? v.f_frsize : v.f_bsize;
    if (!b || v.f_bavail > v.f_blocks) return -1;
    /* Each journal is below 1 KiB. Reserve 8 rounded 4 KiB allocations
     * for the records, scratch and metadata, plus 64 KiB of headroom. */
    blocks = copies * (1 + (TX_BYTES-1) / b) + 8 * (1 + 4095 / b) + 1 + 65535 / b;
    return v.f_bavail >= blocks ? 0 : -1;
}

static int discard(struct store *s, int id)
{
    struct stat st;
    int rc = inspect(s, id, &st);
    if (rc <= 0) return rc;
    if (unlink(s->path[id])) return -1;
    POINT("unlink");
    return flush(s->root) || inspect(s, id, &st) != 0 ? -1 : 0;
}

static int publish(struct store *s, int src, int dst)
{
    struct stat from, to;
    if (inspect(s, src, &from) != 1 || inspect(s, dst, &to) < (dst == LIVE ? 1 : 0) ||
        rename(s->path[src], s->path[dst])) return -1;
    POINT(dst == LIVE ? "switch" : "journal");
    if (flush(s->root) || inspect(s, dst, &to) != 1 || !same(&from, &to) ||
        inspect(s, src, &from) != 0) return -1;
    return 0;
}

static int transfer(int fd, void *data, size_t n, off_t off, int writing)
{
    char *buf = data;
    while (n > 0) {
        ssize_t k = writing ? write(fd, buf, n) : pread(fd, buf, n, off);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return -1;
        if (writing) POINT("write");
        n -= (size_t)k;
        buf += k;
        off += k;
    }
    return 0;
}

static int matches(int fd, off_t offset, const char *hash)
{
    char got[65];
    struct stat st;
    return offset >= 0 && !fstat(fd, &st) && S_ISREG(st.st_mode) &&
           st.st_size >= TX_BYTES && offset <= st.st_size - TX_BYTES &&
           !digest_fd(fd, offset, TX_BYTES, got) && !strcmp(got, hash);
}

static int atlas(struct store *s, int id, mode_t mode, const char *hash)
{
    struct stat st;
    int fd = file(s, id, O_RDONLY);
    int ok = fd >= 0 && !fstat(fd, &st) && owned(&st, mode) &&
             st.st_size == TX_BYTES && matches(fd, 0, hash);
    return fd >= 0 && !close(fd) && ok ? 0 : -1;
}

static int prepare(struct store *s, int id, int src, off_t offset,
                   mode_t mode, const char *hash)
{
    size_t pos = 0;
    char *buf = malloc(65536);
    int fd, rc = -1;
    if (!buf) return -1;
    fd = file(s, id, O_WRONLY | O_CREAT | O_EXCL);
    if (fd >= 0) {
        while (pos < TX_BYTES) {
            size_t n = TX_BYTES-pos < 65536 ? TX_BYTES-pos : 65536;
            if (transfer(src, buf, n, offset + (off_t)pos, 0) ||
                transfer(fd, buf, n, 0, 1)) break;
            pos += n;
        }
        if (pos == TX_BYTES && !fchmod(fd, mode)) {
            POINT("mode");
            rc = flush(fd);
        }
        if (close(fd)) rc = -1;
    }
    free(buf);
    if (rc || flush(s->root)) return -1;
    return atlas(s, id, mode, hash);
}

/* Only bytes on disk. Neither native integers nor pointers cross this boundary.
 * P = preparing, I = intent, R = restart pending, D = confirmed, A = at rest. */
struct build { char version[65], hash[65]; };
struct body {
    char magic[4], generation[16];
    char phase, rollback, slot, mode;
    struct build source, previous, target;
    char history[4][128];
};
struct record { struct body b; char checksum[65]; };

static const char digits[] = "0123456789abcdef";
static const char labels[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-";

static int valid(const char *version, const char *hash)
{
    size_t i;
    if (!version || !hash || !*version) return 0;
    for (i = 0; i < 64 && version[i]; i++)
        if (!strchr(labels, version[i])) return 0;
    if (version[i]) return 0;
    for (i = 0; i < 64; i++)
        if (!hash[i] || !strchr(digits, hash[i])) return 0;
    return !hash[64];
}

static int optional(const struct build *p)
{
    return valid(p->version, p->hash) || (!p->version[0] && !p->hash[0]);
}

static uint64_t generation(const struct body *b)
{
    uint64_t n = 0;
    int i;
    for (i = 0; i < 16; ++i) {
        const char *p = strchr(digits, b->generation[i]);
        if (!p || !*p) return 0;
        n = n * 16 + (unsigned)(p - digits);
    }
    return n;
}

static mode_t live_mode(const struct body *b)
{
    return b->mode == '4' ? 0644 : 0600;
}

static int previous(const struct body *b) { return b->slot == '1' ? BACK1 : BACK0; }
static int reserve(const struct body *b) { return b->slot == '1' ? BACK0 : BACK1; }

static int sane(const struct record *r, int slot)
{
    const struct body *b = &r->b;
    char hash[65];
    uint64_t gen = generation(b);
    int i;
    digest_bytes(b, sizeof(*b), hash);
    if (memcmp(hash, r->checksum, sizeof(hash)) || memcmp(b->magic, "AT01", 4) ||
        !gen || (int)(gen & 1) != slot ||
        (b->mode != '4' && b->mode != '6') || (b->slot != '0' && b->slot != '1') ||
        !valid(b->source.version, b->source.hash) || !optional(&b->previous) ||
        !optional(&b->target)) return 0;
    for (i = 0; i < 4; i++) {
        const char *h = b->history[i];
        if (!memchr(h, 0, 128)) return 0;
        for (; *h; ++h)
            if (!strchr(labels, *h) && *h != ' ' && *h != '>') return 0;
    }
    if (b->phase == 'A' || b->phase == 'D') return !b->rollback && !b->target.version[0];
    if ((b->phase != 'P' && b->phase != 'I' && b->phase != 'R') ||
        !b->target.version[0] || !strcmp(b->target.hash, b->source.hash) ||
        !strcmp(b->target.version, b->source.version)) return 0;
    return !b->rollback || (b->rollback == 1 &&
           !memcmp(&b->target, &b->previous, sizeof(b->target)));
}

/* Distinguish invalid contents (repairable from the other slot) from an
 * unsafe path or I/O error (never fall back to potentially stale data). */
static int read_slot(struct store *s, int slot, struct record *r)
{
    int fd, rc;
    struct stat st;
    rc = inspect(s, SLOT0+slot, &st);
    if (rc <= 0) return rc;
    if (st.st_size != sizeof(*r)) return 0;
    fd = file(s, SLOT0+slot, O_RDONLY);
    if (fd < 0) return -1;
    rc = transfer(fd, r, sizeof(*r), 0, 0);
    if (close(fd) || rc) return -1;
    return sane(r, slot);
}

static int save(struct store *s, struct body *b)
{
    struct record r, check;
    uint64_t gen = generation(b) + 1;
    int slot = (int)(gen & 1), fd, rc, i;
    if (!gen) return -1;
    for (i = 15; i >= 0; --i) {
        b->generation[i] = digits[gen & 15];
        gen >>= 4;
    }
    r.b = *b;
    digest_bytes(b, sizeof(*b), r.checksum);
    if (!sane(&r, slot)) return -1;
    fd = file(s, WRITE, O_WRONLY | O_CREAT | O_EXCL);
    if (fd < 0) return -1;
    rc = transfer(fd, &r, sizeof(r), 0, 1) || flush(fd);
    if (close(fd) || rc || publish(s, WRITE, SLOT0+slot) ||
        read_slot(s, slot, &check) != 1 || memcmp(&r, &check, sizeof(r))) return -1;
    return 0;
}

/* Return 1 when another publication is needed before retiring old backups. */
static int latest(struct store *s, struct body *b)
{
    struct record pair[2];
    int a = read_slot(s, 0, &pair[0]), c = read_slot(s, 1, &pair[1]);
    int index;
    uint64_t first, second;
    if (a < 0 || c < 0 || !(a || c)) return -1;
    if (!a || !c) {
        *b = pair[a ? 0 : 1].b;
        return 1;
    }
    first = generation(&pair[0].b);
    second = generation(&pair[1].b);
    if (first > second ? first-second != 1 : second-first != 1) return -1;
    index = second > first;
    *b = pair[index].b;
    return b->phase == 'D' && pair[1-index].b.phase != 'D';
}

static int unchanged(struct store *s, const struct body *b)
{
    struct body actual;
    return latest(s, &actual) != 0 || memcmp(b, &actual, sizeof(actual)) ? -1 : 0;
}

static int evidence(struct store *s, const struct body *b)
{
    if (b->previous.version[0] && atlas(s, previous(b), 0600, b->previous.hash))
        return -1;
    if (b->phase == 'R') {
        return atlas(s, reserve(b), 0600, b->source.hash) ||
               atlas(s, LIVE, live_mode(b), b->target.hash) ? -1 : 0;
    }
    return atlas(s, LIVE, live_mode(b), b->source.hash);
}

static void event(struct body *b, const char *action)
{
    int i = 0;
    while (i < 4 && b->history[i][0]) ++i;
    if (i == 4) {
        memmove(b->history, b->history+1, 3 * sizeof(b->history[0]));
        --i;
    }
    memset(b->history[i], 0, sizeof(b->history[i]));
    snprintf(b->history[i], sizeof(b->history[i]), "%s %.42s -> %s",
             action, b->source.version, b->target.version);
}

static void clear_target(struct body *b)
{
    memset(&b->target, 0, sizeof(b->target));
    b->rollback = 0;
}

static void describe(const struct body *b, struct tx_state *out)
{
    const struct build *live = b->phase == 'R' ? &b->target : &b->source;
    struct body view = *b;
    memset(out, 0, sizeof(*out));
    out->phase = b->phase == 'R' ? TX_RESTART : b->phase == 'D' ? TX_DONE : TX_IDLE;
    out->generation = generation(b);
    strcpy(out->version, live->version);
    strcpy(out->hash, live->hash);
    if (b->phase == 'R') event(&view, "restart pending");
    else if (b->previous.version[0]) {
        out->rollback = 1;
        strcpy(out->previous, b->previous.version);
    }
    memcpy(out->history, view.history, sizeof(out->history));
}

static int cleanup(struct store *s, const struct body *b)
{
    if (discard(s, STAGE)) return -1;
    if (!b->previous.version[0] && discard(s, previous(b))) return -1;
    if (b->phase != 'R' && discard(s, reserve(b))) return -1;
    return 0;
}

static int recover(struct store *s, struct body *b)
{
    int repair = latest(s, b);
    if (repair < 0) return -1;
    if (b->phase == 'P' || b->phase == 'I') {
        if (!evidence(s, b)) {
            event(b, "interrupted");
            clear_target(b);
            b->phase = 'A';
        } else {
            if (b->phase != 'I') return -1;
            b->phase = 'R';
            if (evidence(s, b) || flush(s->root)) return -1;
        }
        repair = 1;
    } else if (evidence(s, b)) return -1;
    if (discard(s, WRITE) || (repair && save(s, b)) ||
        unchanged(s, b) || cleanup(s, b)) return -1;
    return 0;
}

int tx_open(const char *dir, struct tx_state *out)
{
    struct store s;
    struct body b;
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    out->phase = TX_RECOVERY;
    if (begin(&s, dir, 0) || finish(&s, recover(&s, &b))) return -1;
    describe(&b, out);
    return 0;
}

int tx_init(const char *dir, const char *version, const char *hash)
{
    struct store s;
    struct body b;
    struct stat st;
    int i;
    if (!valid(version, hash) || begin(&s, dir, 1)) return -1;
    for (i = STAGE; i < COUNT; i++)
        if (inspect(&s, i, &st) != 0) return finish(&s, -1);
    if (inspect(&s, LIVE, &st) != 1) return finish(&s, -1);
    memset(&b, 0, sizeof(b));
    memcpy(b.magic, "AT01", 4);
    b.phase = 'A';
    b.slot = '0';
    b.mode = owned(&st, 0644) ? '4' : '6';
    strcpy(b.source.version, version);
    strcpy(b.source.hash, hash);
    if (evidence(&s, &b) || space(&s, 0) || flush(s.lock) || flush(s.root) ||
        discard(&s, WRITE) || save(&s, &b) || save(&s, &b)) return finish(&s, -1);
    return finish(&s, 0);
}

/* Never complete an interrupted transaction as a side effect of a new request.
 * Recovery is explicit via tx_open, which invalidates any stale snapshots. */
static int approved(struct store *s, struct body *b, const struct tx_state *before)
{
    struct tx_state current;
    if (!before || latest(s, b) ||
        (b->phase != 'A' && b->phase != 'R' && b->phase != 'D') || evidence(s, b))
        return 0;
    describe(b, &current);
    return current.generation == before->generation && current.phase == before->phase &&
           current.rollback == before->rollback &&
           !memcmp(current.hash, before->hash, sizeof(current.hash)) &&
           !memcmp(current.version, before->version, sizeof(current.version)) &&
           !memcmp(current.previous, before->previous, sizeof(current.previous)) &&
           !memcmp(current.history, before->history, sizeof(current.history));
}

int tx_status(const char *dir, const struct tx_state *expected)
{
    struct store s;
    struct body b;
    if (!expected || begin(&s, dir, 0)) return -1;
    return finish(&s, approved(&s, &b, expected) ? 0 : -1);
}

static int switch_atlas(struct store *s, struct body *b, int fd, off_t offset,
                        int (*guard)(void *, int), void *context)
{
    int live, rc;
    struct body original = *b;
    clear_target(&original);
    if (!guard || b->phase == 'R' || generation(b) > UINT64_MAX - 8 ||
        !strcmp(b->target.hash, b->source.hash) ||
        !strcmp(b->target.version, b->source.version) ||
        !matches(fd, offset, b->target.hash) || space(s, 2) ||
        guard(context, 0) != 1 || unchanged(s, &original) ||
        evidence(s, &original) || space(s, 2)) return -1;
    b->phase = 'P';
    if (save(s, b)) return -1;
    live = file(s, LIVE, O_RDONLY);
    if (live < 0) return -1;
    rc = prepare(s, reserve(b), live, 0, 0600, b->source.hash);
    if (close(live) || rc ||
        prepare(s, STAGE, fd, offset, live_mode(b), b->target.hash)) return -1;

    /* Both generations now explain a cut on either side of the live rename.
     * The package and removable media are no longer needed. */
    b->phase = 'I';
    if (save(s, b) || save(s, b) || space(s, 0) || guard(context, 1) != 1 ||
        unchanged(s, b) || evidence(s, b) ||
        atlas(s, reserve(b), 0600, b->source.hash) ||
        atlas(s, STAGE, live_mode(b), b->target.hash) || space(s, 0) ||
        publish(s, STAGE, LIVE)) return -1;
    b->phase = 'R';
    if (evidence(s, b) || save(s, b) || unchanged(s, b)) return -1;
    return 0;
}

int tx_install(const char *dir, const struct tx_state *before, int fd, off_t offset,
               const char *target, const char *target_hash,
               int (*guard)(void *, int), void *context)
{
    struct store s;
    struct body b;
    int rc;
    if (!valid(target, target_hash) || begin(&s, dir, 0)) return -1;
    if (!approved(&s, &b, before) || b.phase == 'R') return finish(&s, -1);
    strcpy(b.target.version, target);
    strcpy(b.target.hash, target_hash);
    rc = switch_atlas(&s, &b, fd, offset, guard, context);
    if (rc) (void)recover(&s, &b);
    return finish(&s, rc);
}

int tx_rollback(const char *dir, const struct tx_state *before,
                int (*guard)(void *, int), void *context)
{
    struct store s;
    struct body b;
    int fd, rc;
    if (begin(&s, dir, 0)) return -1;
    if (!approved(&s, &b, before) || !before->rollback) return finish(&s, -1);
    b.target = b.previous;
    b.rollback = 1;
    fd = file(&s, previous(&b), O_RDONLY);
    if (fd < 0) return finish(&s, -1);
    rc = switch_atlas(&s, &b, fd, 0, guard, context);
    if (close(fd)) rc = -1;
    if (rc) (void)recover(&s, &b);
    return finish(&s, rc);
}

int tx_boot(const char *dir, const struct tx_state *before)
{
    struct store s;
    struct body b;
    if (begin(&s, dir, 0)) return -1;
    if (!approved(&s, &b, before) || b.phase != 'R') return finish(&s, -1);
    event(&b, b.rollback ? "rolled back" : "installed");
    if (b.rollback) memset(&b.previous, 0, sizeof(b.previous));
    else b.previous = b.source;
    b.slot = b.slot == '1' ? '0' : '1';
    b.source = b.target;
    clear_target(&b);
    b.phase = 'D';
    if (save(&s, &b) || save(&s, &b) || unchanged(&s, &b) ||
        evidence(&s, &b) || cleanup(&s, &b)) return finish(&s, -1);
    return finish(&s, 0);
}
