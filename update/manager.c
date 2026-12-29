#include "manager.h"
#include "digest.h"
#include "http.h"
#include "media.h"
#include "package.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef UPDATE_PROBE
#define SHADOW 0
#else
#define SHADOW 1
#endif

/* The controller owns all descriptors and session state. While a switch runs
 * the worker borrows a frozen selection. Only the fence fields are shared. */
struct manager {
    const struct settings *s;
    struct tx_state base;
    struct plan plan;
    char profile[65], nonce[33], previous[33], operation[33], ids[24][17];
    char ip[16], code[7], secret[33], measured[65];
    const char *phase, *storage, *message;
    unsigned char key[32];
    unsigned index;
    struct http *phone;
    struct volume media;
    int selected, fd, cleanup, readonly, pinned;
    size_t size;
    uint64_t deadline, next_poll, last;
    time_t wall;
    pthread_t thread;
    pthread_mutex_t lock;
    int running, rollback, cancelled, sealed, done, result;
};

static int is(struct manager *m, const char *name) { return !strcmp(m->phase, name); }

static void rotate(struct manager *m, int async)
{
    if (async) strcpy(m->previous, m->nonce);
    else m->previous[0] = 0;
    if (random_hex(m->nonce, 16)) abort();
}

static void close_phone(struct manager *m)
{
    if (m->phone) http_close(m->phone);
    m->phone = NULL;
    m->secret[0] = m->code[0] = 0;
}

static void release(struct manager *m)
{
    close_phone(m);
    if (m->fd >= 0 && close(m->fd)) m->cleanup = 0;
    if (m->pinned) volume_close(&m->media);
    m->pinned = m->readonly = 0;
    m->fd = m->selected = -1;
    m->size = m->deadline = 0;
    m->operation[0] = m->previous[0] = m->measured[0] = 0;
    m->storage = m->message = "";
}

static void home(struct manager *m)
{
    release(m);
    switch (m->base.phase) {
    case TX_RECOVERY: m->phase = "recovery"; break;
    case TX_RESTART: m->phase = "reboot"; break;
    case TX_DONE: m->phase = "complete"; break;
    default: m->phase = "idle"; break;
    }
}

static void fail(struct manager *m, const char *reason)
{
    home(m);
    rotate(m, 0);
    if (m->base.phase != TX_RECOVERY && m->base.phase != TX_RESTART) m->phase = "failed";
    m->message = reason;
}

struct manager *manager_start(const struct settings *s)
{
    struct manager *m = calloc(1, sizeof(*m));
    struct stat d;
    if (!m || lstat(s->dir, &d) || !S_ISDIR(d.st_mode) || d.st_uid != geteuid() ||
        (d.st_mode & 07777) != 0700 || identity(s, m->profile, m->key) ||
        random_hex(m->nonce, 16) || pthread_mutex_init(&m->lock, NULL)) {
        free(m);
        return NULL;
    }
    m->s = s;
    m->fd = -1;
    m->cleanup = 1;
#ifdef UPDATE_PROBE
    strcpy(m->base.version, "atlas-1");
    if (atlas_hash(s, m->base.hash)) m->base.phase = TX_RECOVERY;
#else
    if (tx_open(s->dir, &m->base)) m->base.phase = TX_RECOVERY;
#endif
    home(m);
    return m;
}

static int current(struct manager *m)
{
    char profile[65];
    unsigned char key[32];
    return !identity(m->s, profile, key) && !strcmp(profile, m->profile) &&
           !memcmp(key, m->key, sizeof(key));
}

static int same_source(struct manager *m)
{
    struct stat st;
    return m->fd >= 0 && !fstat(m->fd, &st) && S_ISREG(st.st_mode) &&
           st.st_size == (off_t)m->size &&
           (m->selected < 0 ? volume_valid(&m->media) && !st.st_nlink :
            volume_same(&m->media, m->selected, m->fd));
}

static int verify(struct manager *m, struct plan *plan)
{
    char hash[65];
    return current(m) && !atlas_hash(m->s, hash) && !strcmp(hash, m->base.hash) &&
           same_source(m) && !package_check(m->fd, m->size, m->key, m->profile, &m->base, plan) &&
           same_source(m);
}

#ifndef UPDATE_PROBE
static int guard(void *context, int final)
{
    struct manager *m = context;
    char hash[65];
    int ok = SHADOW && current(m) && (m->rollback ||
        (same_source(m) && !digest_fd(m->fd, 0, m->size, hash) && !strcmp(hash, m->plan.archive)));
    pthread_mutex_lock(&m->lock);
    ok = ok && !m->cancelled && clock_ms() < m->deadline;
    if (ok && final) m->sealed = 1;
    pthread_mutex_unlock(&m->lock);
    return ok;
}

static void *worker(void *context)
{
    struct manager *m = context;
    struct plan fresh;
    int rc = -1;
    if (m->rollback) rc = tx_rollback(m->s->dir, &m->base, guard, m);
    else if (verify(m, &fresh) && !strcmp(fresh.archive, m->plan.archive) &&
             !strcmp(fresh.hash, m->plan.hash) && !strcmp(fresh.target, m->plan.target))
        rc = tx_install(m->s->dir, &m->base, m->fd, fresh.offset, fresh.target, fresh.hash, guard, m);
    pthread_mutex_lock(&m->lock);
    m->result = rc;
    m->done = 1;
    pthread_mutex_unlock(&m->lock);
    return NULL;
}

#endif

static int launch(struct manager *m, int rollback)
{
#ifdef UPDATE_PROBE
    (void)m;
    (void)rollback;
    return 0;
#else
    if (!SHADOW || !m->cleanup || m->readonly || m->base.phase == TX_RECOVERY ||
        m->base.phase == TX_RESTART || clock_ms() >= m->deadline) return 0;
    m->rollback = rollback;
    m->cancelled = m->sealed = m->done = 0;
    if (pthread_create(&m->thread, NULL, worker, m)) {
        fail(m, "Executor unavailable");
        return 0;
    }
    m->running = 1;
    m->phase = "installing";
    return 1;
#endif
}

static int cancel_switch(struct manager *m)
{
    int accepted;
    pthread_mutex_lock(&m->lock);
    accepted = !m->sealed && !m->done && !m->cancelled;
    if (accepted) m->cancelled = 1;
    pthread_mutex_unlock(&m->lock);
    return accepted;
}

static void collect(struct manager *m)
{
#ifdef UPDATE_PROBE
    (void)m;
#else
    int done;
    pthread_mutex_lock(&m->lock);
    done = m->done;
    pthread_mutex_unlock(&m->lock);
    if (!done) return;
    pthread_join(m->thread, NULL);
    m->running = 0;
    if (tx_open(m->s->dir, &m->base)) m->base.phase = TX_RECOVERY;
    if (m->result && !m->cancelled) fail(m, "Switch interrupted. Check status.");
    else { home(m); rotate(m, 0); }
#endif
}

void manager_stop(struct manager *m)
{
    if (m->running) {
        cancel_switch(m);
        pthread_join(m->thread, NULL);
    }
    release(m);
    pthread_mutex_destroy(&m->lock);
    free(m);
}

static int begin(void *context, size_t bytes)
{
    struct manager *m = context;
    int fd;
    if (m->readonly || !m->pinned || m->fd >= 0) return -1;
    fd = volume_spool(&m->media, bytes, &m->cleanup);
    if (fd < 0) return -1;
    m->fd = dup(fd);
    if (m->fd < 0) { close(fd); return -1; }
    m->size = bytes;
    return fd;
}

#ifndef UPDATE_PROBE
static int check_history(void *context)
{
    struct manager *m = context;
    if (!tx_status(m->s->dir, &m->base)) return 1;
    memset(&m->base, 0, sizeof(m->base));
    m->base.phase = TX_RECOVERY;
    return 0;
}
#endif

static int open_phone(struct manager *m)
{
    char token[65], rows[544] = "[";
    int i;
    if (endpoint(m->ip, &m->index) || random_pin(m->code) ||
        random_hex(m->secret, 16) || random_hex(token, 32)) return -1;
    for (i = 0; i < 4 && m->base.history[i][0]; ++i) {
        /* Journal validation restricts these four entries to safe ASCII. */
        strcat(rows, i ? ",\"" : "\"");
        strcat(rows, m->base.history[i]);
        strcat(rows, "\"");
    }
    strcat(rows, "]");
    m->phone = http_open(m->ip, m->s->web, m->code, m->secret, token,
                         m->base.version, m->readonly ? rows : NULL, begin, m);
    if (!m->phone) return -1;
#ifndef UPDATE_PROBE
    if (m->readonly) http_history_guard(m->phone, check_history);
#endif
    m->phase = "pairing";
    return 0;
}

void manager_tick(struct manager *m)
{
    uint64_t now = clock_ms();
    time_t wall = time(NULL);
    int expired = m->deadline && (now >= m->deadline || now < m->last ||
        now - m->last > 10000 || wall < m->wall || wall - m->wall > 10);
    m->last = now;
    m->wall = wall;
    if (m->running) {
        if (expired) cancel_switch(m);
        collect(m);
        return;
    }
    if (!m->deadline) return;
    if (expired) { fail(m, "Session expired"); return; }
    if (now >= m->next_poll) {
        char ip[16];
        unsigned index;
        m->next_poll = now + 500;
        if ((m->pinned && !volume_valid(&m->media)) ||
            (m->phone && (endpoint(ip, &index) || index != m->index || strcmp(ip, m->ip)))) {
            fail(m, "Storage or network changed");
            return;
        }
    }
    if (!m->phone) return;
    switch (http_poll(m->phone, now)) {
    case HTTP_APPROVE:
        if (!is(m, "approve")) { rotate(m, 1); m->phase = "approve"; }
        break;
    case HTTP_RECEIVING: m->phase = "receiving"; break;
    case HTTP_RECEIVED:
        close_phone(m);
        if (!same_source(m)) { fail(m, "Incomplete upload"); break; }
        m->phase = "selected";
        rotate(m, 1);
        break;
    case HTTP_CANCELLED: home(m); rotate(m, 0); break;
    case HTTP_FAILED: fail(m, "Phone session ended"); break;
    }
}

static int start(struct manager *m, const char *cmd)
{
    static const char *card[] = {"SD 1 A", "SD 1 B", "SD 2 A", "SD 2 B",
                                 "OPEN sd1 A", "OPEN sd1 B", "OPEN sd2 A", "OPEN sd2 B"};
    int i, slot = -1, browse = 0;
    if (!strcmp(cmd, "RESULT")) {
        if (!is(m, "history")) return 0;
    } else if (m->deadline && !is(m, "browse")) return 0;
    else if (strcmp(cmd, "HISTORY") && strcmp(cmd, "OPEN internal")) {
        for (i = 0; i < 8 && strcmp(cmd, card[i]); ++i) {}
        if (i == 8) return 0;
        slot = i % 2;
        browse = i < 4;
    }
    home(m);
    if (random_hex(m->operation, 16)) { fail(m, "Session unavailable"); return 0; }
    m->deadline = clock_ms() + 300000;
    m->next_poll = 0;
    if (!strcmp(cmd, "HISTORY")) { m->phase = "history"; return 1; }
    m->readonly = !strcmp(cmd, "RESULT");
    if (!m->readonly) {
        m->storage = slot < 0 ? "internal" : strchr(cmd, '1') ? "sd1" : "sd2";
        if (volume_pin(&m->media, slot < 0 ? m->s->dir : m->s->card[slot], slot >= 0)) {
            fail(m, "Storage unavailable");
            return 0;
        }
        m->pinned = 1;
    }
    if (browse) {
        if (volume_scan(&m->media)) { fail(m, "Card unavailable"); return 0; }
        for (i = 0; i < m->media.count; ++i)
            if (random_hex(m->ids[i], 8)) { fail(m, "Selection unavailable"); return 0; }
        m->phase = "browse";
    } else if (open_phone(m)) { fail(m, "Phone unavailable"); return 0; }
    return 1;
}

static int action(struct manager *m, char *cmd)
{
    char *nonce = strrchr(cmd, ' ');
    int i, cancel;
    if (!nonce || strlen(++nonce) != 32) return 0;
    nonce[-1] = 0;
    cancel = !strcmp(cmd, "CANCEL");
    if (strcmp(nonce, m->nonce) && (!cancel || strcmp(nonce, m->previous))) return 0;
    rotate(m, 0);
    if (m->running) return cancel && cancel_switch(m);
    if (cancel && m->deadline) { home(m); return 1; }
    if (m->base.phase == TX_RESTART || m->base.phase == TX_RECOVERY || !m->cleanup) return 0;
    if (is(m, "approve") && !strcmp(cmd, "PAIR")) {
        if (http_approve(m->phone)) { fail(m, "Pairing failed"); return 0; }
        m->phase = "ready";
        return 1;
    }
    if (is(m, "browse") && !strncmp(cmd, "SELECT ", 7)) {
        for (i = 0; i < m->media.count; ++i) {
            if (strcmp(cmd+7, m->ids[i])) continue;
            m->fd = volume_select(&m->media, i);
            if (m->fd < 0) { fail(m, "Card changed"); return 0; }
            m->selected = i;
            m->size = m->media.items[i].size;
            m->phase = "selected";
            return 1;
        }
        return 0;
    }
    if (is(m, "selected") && !strcmp(cmd, "CHECK")) {
        char digest[65] = "";
        if (!same_source(m) || digest_fd(m->fd, 0, m->size, digest) || !verify(m, &m->plan) ||
            strcmp(digest, m->plan.archive)) {
            fail(m, "Invalid or incompatible package");
            strcpy(m->measured, digest);
            return 0;
        }
        strcpy(m->measured, digest);
        m->phase = "verified";
        return 1;
    }
    if (is(m, "verified") && !strcmp(cmd, "INSTALL")) return launch(m, 0);
    if (is(m, "history") && m->base.rollback && !strcmp(cmd, "ROLLBACK")) return launch(m, 1);
    return start(m, cmd);
}

/* Never present a completed switch or share history from a stale cache.
 * Keep startup reconciliation out of all status reads. */
static void refresh(struct manager *m, int explicit_action)
{
#ifndef UPDATE_PROBE
    if (!m->running && m->base.phase != TX_RECOVERY &&
        (explicit_action || is(m, "complete") || is(m, "reboot") || is(m, "history") ||
         is(m, "verified") || m->readonly) &&
        !check_history(m)) fail(m, "Resource or backup changed");
#else
    (void)m;
    (void)explicit_action;
#endif
}

int manager_request(struct manager *m, char *line, char *reply, size_t max)
{
    int accepted, i, n, abortable = 0;
    size_t used = 0;
    /* Check before an action can leave the result screen. Back must
     * release the session even when the previous copy is damaged. */
    int cancel = !strncmp(line, "CANCEL ", 7);
    if (!cancel) refresh(m, strcmp(line, "STATE") != 0);
    accepted = action(m, line);
    if (cancel) refresh(m, 1);
#define ADD(...) do { n = snprintf(reply+used, max-used, __VA_ARGS__); \
    if (n < 0 || (size_t)n >= max-used) return -1; \
    used += (size_t)n; } while (0)
    if (m->running) {
        pthread_mutex_lock(&m->lock);
        abortable = !m->sealed && !m->cancelled && !m->done;
        pthread_mutex_unlock(&m->lock);
    }
    ADD("accepted=%d\nphase=%s\nnonce=%s\noperation=%s\nnative=1\nsimulation=%d\n",
        accepted, m->phase, m->nonce, m->operation, SHADOW);
    ADD("safe=%d\nabortable=%d\nreadonly=%d\nrollback=%d\ncleanup=%d\n",
        SHADOW && m->cleanup && m->base.phase != TX_RECOVERY && m->base.phase != TX_RESTART,
        abortable, m->readonly, SHADOW && m->base.rollback, m->cleanup);
    ADD("version=%s\nmmi=unverified\nstorage=%s\nmessage=%s\n", m->base.version,
        m->storage, *m->message ? m->message : SHADOW ? "Private atlas copy" : "Inspection only");
    if (m->phone && (is(m, "pairing") || is(m, "approve")))
        ADD("code=%s\nurl=http://%s:%u/#%s\n", m->code, m->ip,
            (unsigned)http_port(m->phone), m->secret);
    if (m->phone && http_total(m->phone))
        ADD("progress=%u\n", (unsigned)(100ULL * http_received(m->phone) / http_total(m->phone)));
    else if (is(m, "ready") || is(m, "installing")) ADD("progress=0\n");
    if (is(m, "browse"))
        for (i = 0; i < m->media.count; ++i)
            ADD("item=%s %s (%lu B)\n", m->ids[i], m->media.items[i].name,
                (unsigned long)m->media.items[i].size);
    if (is(m, "selected") || is(m, "verified"))
        ADD("source=%s\nfilesize=%lu\n",
            m->selected < 0 ? "Phone" : m->media.items[m->selected].name, (unsigned long)m->size);
    if (m->measured[0]) ADD("sha256=%s\n", m->measured);
    if (is(m, "verified")) ADD("target=%s\n", m->plan.target);
    if (is(m, "history") && m->base.rollback) ADD("target=%s\n", m->base.previous);
    for (i = 0; i < 4 && m->base.history[i][0]; ++i) ADD("history=%s\n", m->base.history[i]);
    ADD("\n");
#undef ADD
    return (int)used;
}
