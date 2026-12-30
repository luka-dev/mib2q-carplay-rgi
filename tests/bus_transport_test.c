/* Real bus cache/wire paths with deterministic allocation and send failures. */
#define ENABLE_LOGGING 0
#include <assert.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/socket.h>
static void *test_malloc(size_t);
static ssize_t test_send(int, const void *, size_t, int);
static int test_mutex_unlock(pthread_mutex_t *);
#define malloc test_malloc
#define send test_send
#define pthread_mutex_unlock test_mutex_unlock
#include "../hook/framework/bus.c"
#undef malloc
#undef send
#undef pthread_mutex_unlock

static int fail_alloc_at, alloc_calls;
static int fail_send_at_byte = -1, sent_bytes, failed_send, sends_after_failure;
static int send_calls;

static void *test_malloc(size_t len) {
    if (fail_alloc_at && ++alloc_calls == fail_alloc_at) return NULL;
    return malloc(len);
}

static ssize_t test_send(int fd, const void *data, size_t len, int flags) {
    ++send_calls;
    if (failed_send) ++sends_after_failure;
    if (fail_send_at_byte >= 0) {
        if (sent_bytes >= fail_send_at_byte) {
            failed_send = 1;
            errno = EPIPE;
            return -1;
        }
        if (len > (size_t)(fail_send_at_byte - sent_bytes))
            len = (size_t)(fail_send_at_byte - sent_bytes);
    }
    if (len > 5) len = 5; /* every header and payload uses short writes */
    ssize_t result = send(fd, data, len, flags);
    if (result > 0) sent_bytes += (int)result;
    return result;
}

static void reset_send_fault(void) {
    fail_send_at_byte = -1;
    sent_bytes = failed_send = sends_after_failure = send_calls = 0;
}

static void drain_queue(void) {
    frame_t f;
    while (q_dequeue_nolock(&f)) frame_dispose(&f);
}

static void assert_wire_frame(int fd, uint16_t type, const void *payload, size_t len) {
    uint8_t header[BUS_HEADER_SIZE], actual[128];
    assert(len <= sizeof(actual));
    assert(read_all(fd, header, sizeof(header)) == 0);
    assert(read_be32(header) == BUS_MAGIC);
    assert(read_be16(header + 8) == type);
    assert(read_be32(header + 12) == len);
    assert(read_all(fd, actual, len) == 0);
    if (len) assert(!memcmp(actual, payload, len));
}

static void cache_allocation_failure(void) {
    const uint8_t old[] = "old cover", newer[] = "new cover";
    int pair[2];
    assert(bus_send(EVT_COVERART, BUS_FLAG_STICKY, old, sizeof(old)) == HOOK_OK);
    drain_queue();
    alloc_calls = 0;
    fail_alloc_at = 2; /* source copy succeeds, replacement sticky copy fails */
    assert(bus_send(EVT_COVERART, BUS_FLAG_STICKY, newer, sizeof(newer)) == HOOK_ERR_MEMORY);
    fail_alloc_at = 0;
    assert(q_is_empty());
    assert(g_types[EVT_COVERART].has_last);
    assert(g_types[EVT_COVERART].last.len == sizeof(old));
    assert(g_types[EVT_COVERART].last.payload);
    assert(!memcmp(g_types[EVT_COVERART].last.payload, old, sizeof(old)));
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    assert(send_sync_snapshot(pair[0], 0, false) == 0);
    assert_wire_frame(pair[1], EVT_SYNC_BEGIN, NULL, 0);
    assert_wire_frame(pair[1], EVT_COVERART, old, sizeof(old));
    assert_wire_frame(pair[1], EVT_SYNC_END, NULL, 0);
    close(pair[0]); close(pair[1]);
}

static pthread_mutex_t reader_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t reader_cond = PTHREAD_COND_INITIALIZER;
static int reader_ready, reader_result;
static void *wait_for_read(void *ctx) {
    int fd = *(int *)ctx;
    uint8_t byte;
    pthread_mutex_lock(&reader_lock);
    reader_ready = 1;
    pthread_cond_signal(&reader_cond);
    pthread_mutex_unlock(&reader_lock);
    reader_result = read_all(fd, &byte, 1);
    return NULL;
}

static void snapshot_failure(void) {
    int pair[2];
    pthread_t reader;
    uint8_t wire[128];
    size_t received = 0;
    ssize_t n;
    reset_send_fault();
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    g_client_fd = pair[0];
    ++g_client_gen;
    assert(pthread_create(&reader, NULL, wait_for_read, &pair[0]) == 0);
    pthread_mutex_lock(&reader_lock);
    while (!reader_ready) pthread_cond_wait(&reader_cond, &reader_lock);
    pthread_mutex_unlock(&reader_lock);
    fail_send_at_byte = 2 * BUS_HEADER_SIZE + 2; /* replay header + partial payload */
    assert(send_sync_snapshot(pair[0], g_client_gen, true) == -1);
    assert(g_client_fd == -1 && failed_send && !sends_after_failure);
    assert(fcntl(pair[0], F_GETFD) >= 0); /* no fd reuse while recv may be active */
    assert(pthread_join(reader, NULL) == 0);
    assert(reader_result == -1); /* retirement wakes the connector's recv */
    release_connection(pair[0], g_client_gen);
    while ((n = recv(pair[1], wire + received, sizeof(wire) - received, 0)) > 0)
        received += (size_t)n;
    assert(n == 0 && received == (size_t)fail_send_at_byte);
    close(pair[1]);
    reset_send_fault();

    /* The private initial handshake must also stop at its first failure. */
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    fail_send_at_byte = 3;
    assert(send_sync_snapshot(pair[0], 0, false) == -1);
    assert(failed_send && !sends_after_failure);
    close(pair[0]); close(pair[1]);
    reset_send_fault();
}

static void reused_descriptor(void) {
    int old_pair[2], pair[2];
    uint8_t payload[] = {1, 2, 3};
    frame_t f = {EVT_RGD_UPDATE, 0, 1, sizeof(payload), payload, 0};
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, old_pair) == 0);
    int old_fd = old_pair[0];
    uint32_t old_gen = ++g_client_gen;
    g_client_fd = old_fd;
    release_connection(old_fd, old_gen);
    close(old_pair[1]);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    /* Force the same descriptor even on hosts with a different allocator. */
    if (pair[1] == old_fd) { int tmp = pair[0]; pair[0] = pair[1]; pair[1] = tmp; }
    if (pair[0] != old_fd) {
        assert(dup2(pair[0], old_fd) == old_fd);
        close(pair[0]); pair[0] = old_fd;
    }
    g_client_fd = pair[0];
    ++g_client_gen;
    reset_send_fault();
    assert(send_frame(old_fd, old_gen, true, &f) == -1);
    assert(!send_calls && g_client_fd == pair[0]);
    disconnect_current_fd_if_matches(old_fd, old_gen, "stale completion");
    assert(g_client_fd == pair[0]);
    assert(send_frame(pair[0], g_client_gen, true, &f) == 0);
    assert_wire_frame(pair[1], f.type, payload, sizeof(payload));
    release_connection(pair[0], g_client_gen);
    close(pair[1]);
}

/* A SYNC_REQ snapshot is copied, then a newer value is queued. The writer must
 * not put the newer value on the wire before the older copy.  Both steps are
 * forced from test_mutex_unlock(), so the result does not depend on scheduling. */
static int race_pair[2];
static pthread_t race_writer;
static int race_armed;
static pthread_mutex_t race_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t race_cv = PTHREAD_COND_INITIALIZER;
static int race_writer_ready;
static __thread int race_in_writer;
static void *race_writer_main(void *ctx) {
    frame_t f;
    (void)ctx;
    race_in_writer = 1;
    pthread_mutex_lock(&g_lock);
    assert(q_dequeue_nolock(&f));
    pthread_mutex_unlock(&g_lock);
    /* Must still be excluded by send_sync_snapshot's g_sock_write hold. */
    assert(pthread_mutex_trylock(&g_sock_write) == EBUSY);
    pthread_mutex_lock(&race_mu);
    race_writer_ready = 1;
    pthread_cond_signal(&race_cv);
    pthread_mutex_unlock(&race_mu);
    assert(send_frame(race_pair[0], g_client_gen, true, &f) == 0);
    frame_dispose(&f);
    return NULL;
}
static void race_new_value(void) {
    race_armed = 0;
    assert(bus_send(EVT_COVERART, BUS_FLAG_STICKY, (const uint8_t *)"new", 3) == HOOK_OK);
    assert(pthread_create(&race_writer, NULL, race_writer_main, NULL) == 0);
    pthread_mutex_lock(&race_mu);
    while (!race_writer_ready) pthread_cond_wait(&race_cv, &race_mu);
    pthread_mutex_unlock(&race_mu);
}

static int test_mutex_unlock(pthread_mutex_t *mutex) {
    int rc = pthread_mutex_unlock(mutex);
    if (race_in_writer) return rc;
    if (mutex == &g_lock && race_armed) race_new_value(); /* the snapshot copy is done */
    /* Whoever releases g_sock_write lets the waiting writer in first: a snapshot that
     * drops the lock between two frames gets the newer value in the middle. */
    if (mutex == &g_sock_write && race_writer_ready) {
        race_writer_ready = 0;
        assert(pthread_join(race_writer, NULL) == 0);
    }
    return rc;
}

static void clear_cache(uint16_t type) {
    drain_queue();
    frame_dispose(&g_types[type].last);
    g_types[type].has_last = false;
    g_types[type].replayed = false;
}

static void snapshot_never_overtaken(void) {
    clear_cache(EVT_COVERART);
    assert(bus_send(EVT_COVERART, BUS_FLAG_STICKY, (const uint8_t *)"old", 3) == HOOK_OK);
    drain_queue();
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, race_pair) == 0);
    g_client_fd = race_pair[0];
    ++g_client_gen;
    reset_send_fault();
    race_armed = 1; /* fires when g_lock is released, right after the snapshot copy */
    assert(send_sync_snapshot(race_pair[0], g_client_gen, true) == 0);
    assert(!race_armed && !race_writer_ready); /* the writer ran and was joined */
    assert_wire_frame(race_pair[1], EVT_SYNC_BEGIN, NULL, 0);
    assert_wire_frame(race_pair[1], EVT_COVERART, "old", 3);
    assert_wire_frame(race_pair[1], EVT_SYNC_END, NULL, 0);
    assert_wire_frame(race_pair[1], EVT_COVERART, "new", 3);
    release_connection(race_pair[0], g_client_gen);
    close(race_pair[1]);
}

/* Frames queued while Java was away: older whole states must not follow the
 * snapshot, but every part of a multi-part publication must. */
static void queued_before_snapshot(void) {
    int pair[2];
    frame_t f;
    clear_cache(EVT_COVERART);
    bus_set_sticky(EVT_APPLINKS_CATALOG, true);
    assert(bus_send(EVT_COVERART, BUS_FLAG_STICKY, (const uint8_t *)"v1", 2) == HOOK_OK);
    assert(bus_send(EVT_COVERART, BUS_FLAG_STICKY, (const uint8_t *)"v2", 2) == HOOK_OK);
    assert(bus_send(EVT_APPLINKS_CATALOG, 0, (const uint8_t *)"p0", 2) == HOOK_OK);
    assert(bus_send(EVT_APPLINKS_CATALOG, 0, (const uint8_t *)"p1", 2) == HOOK_OK);
    assert(bus_send(EVT_APPLINKS_CATALOG, BUS_FLAG_STICKY, (const uint8_t *)"p2", 2) == HOOK_OK);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    reset_send_fault();
    assert(send_sync_snapshot(pair[0], 0, false) == 0);
    g_client_fd = pair[0];
    ++g_client_gen;
    while (q_dequeue_nolock(&f)) {
        assert(send_frame(pair[0], g_client_gen, true, &f) == 0);
        frame_dispose(&f);
    }
    assert_wire_frame(pair[1], EVT_SYNC_BEGIN, NULL, 0);
    assert_wire_frame(pair[1], EVT_COVERART, "v2", 2);
    assert_wire_frame(pair[1], EVT_APPLINKS_CATALOG, "p2", 2);
    assert_wire_frame(pair[1], EVT_SYNC_END, NULL, 0);
    assert_wire_frame(pair[1], EVT_COVERART, "v2", 2); /* v1 is gone */
    assert_wire_frame(pair[1], EVT_APPLINKS_CATALOG, "p0", 2);
    assert_wire_frame(pair[1], EVT_APPLINKS_CATALOG, "p1", 2);
    assert_wire_frame(pair[1], EVT_APPLINKS_CATALOG, "p2", 2);
    release_connection(pair[0], g_client_gen);
    close(pair[1]);
    clear_cache(EVT_COVERART);
    clear_cache(EVT_APPLINKS_CATALOG);
    bus_set_sticky(EVT_APPLINKS_CATALOG, false);
}

/* EVT_RGD_UPDATE carries one-shot lane clears (lgN_index=-1) that later frames
 * omit.  Queued RGD updates before a snapshot must all be delivered so the
 * lane clear is not lost while the latest update still lands last. */
static void rgd_lane_clear_preserved(void) {
    int pair[2];
    frame_t f;
    clear_cache(EVT_RGD_UPDATE);
    assert(bus_send(EVT_RGD_UPDATE, BUS_FLAG_STICKY, (const uint8_t *)"lg0_index:n:-1\n", 15) == HOOK_OK);
    assert(bus_send(EVT_RGD_UPDATE, BUS_FLAG_STICKY, (const uint8_t *)"dist:n:400\n", 11) == HOOK_OK);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    reset_send_fault();
    assert(send_sync_snapshot(pair[0], 0, false) == 0);
    g_client_fd = pair[0];
    ++g_client_gen;
    while (q_dequeue_nolock(&f)) {
        assert(send_frame(pair[0], g_client_gen, true, &f) == 0);
        frame_dispose(&f);
    }
    assert_wire_frame(pair[1], EVT_SYNC_BEGIN, NULL, 0);
    assert_wire_frame(pair[1], EVT_RGD_UPDATE, "dist:n:400\n", 11);
    assert_wire_frame(pair[1], EVT_SYNC_END, NULL, 0);
    assert_wire_frame(pair[1], EVT_RGD_UPDATE, "lg0_index:n:-1\n", 15);
    assert_wire_frame(pair[1], EVT_RGD_UPDATE, "dist:n:400\n", 11);
    release_connection(pair[0], g_client_gen);
    close(pair[1]);
    clear_cache(EVT_RGD_UPDATE);

    /* Overflow case: if a full ring dropped the newest RGD update, draining the
     * ring must flush the cached newest value last so stale queued RGD cannot win. */
    for (int i = 0; i < SEND_QUEUE_CAPACITY; i++) {
        assert(bus_send(EVT_RGD_UPDATE, BUS_FLAG_STICKY, (const uint8_t *)"dist:n:900\n", 11) == HOOK_OK);
    }
    assert(bus_send(EVT_RGD_UPDATE, BUS_FLAG_STICKY, (const uint8_t *)"dist:n:100\n", 11) == HOOK_ERR_BUSY);
    assert(g_types[EVT_RGD_UPDATE].overflow_dropped);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    reset_send_fault();
    assert(send_sync_snapshot(pair[0], 0, false) == 0);
    g_client_fd = pair[0];
    ++g_client_gen;
    drain_queue();
    assert(dequeue_overflow_nolock(&f));
    assert(!g_types[EVT_RGD_UPDATE].overflow_dropped);
    assert(send_frame(pair[0], g_client_gen, true, &f) == 0);
    frame_dispose(&f);
    assert_wire_frame(pair[1], EVT_SYNC_BEGIN, NULL, 0);
    assert_wire_frame(pair[1], EVT_RGD_UPDATE, "dist:n:100\n", 11);
    assert_wire_frame(pair[1], EVT_SYNC_END, NULL, 0);
    assert_wire_frame(pair[1], EVT_RGD_UPDATE, "dist:n:100\n", 11);
    release_connection(pair[0], g_client_gen);
    close(pair[1]);
    clear_cache(EVT_RGD_UPDATE);
}

/* Even if g_tx_seq wraps or resets across an init retry, the 64-bit monotonic
 * pub_seq must never suppress fresh sticky updates after a prior snapshot. */
static void pub_seq_survives_tx_seq_reset(void) {
    int pair[2];
    frame_t f;
    clear_cache(EVT_COVERART);
    g_tx_seq = 100;
    assert(bus_send(EVT_COVERART, BUS_FLAG_STICKY, (const uint8_t *)"v1", 2) == HOOK_OK);
    drain_queue();
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    reset_send_fault();
    assert(send_sync_snapshot(pair[0], 0, false) == 0);
    g_client_fd = pair[0];
    ++g_client_gen;
    g_tx_seq = 1; /* simulate wrap/reset */
    assert(bus_send(EVT_COVERART, BUS_FLAG_STICKY, (const uint8_t *)"v2", 2) == HOOK_OK);
    assert(q_dequeue_nolock(&f));
    assert(send_frame(pair[0], g_client_gen, true, &f) == 0);
    frame_dispose(&f);
    assert_wire_frame(pair[1], EVT_SYNC_BEGIN, NULL, 0);
    assert_wire_frame(pair[1], EVT_COVERART, "v1", 2);
    assert_wire_frame(pair[1], EVT_SYNC_END, NULL, 0);
    assert_wire_frame(pair[1], EVT_COVERART, "v2", 2);
    release_connection(pair[0], g_client_gen);
    close(pair[1]);
    clear_cache(EVT_COVERART);
}

/* No Java server: the timer and the reconnect backoff must not hold up exit,
 * including when monotonic condvar init failed and wait_or_stop uses slices. */
static void shutdown_is_prompt(void) {
    uint64_t t0;
    assert(bus_init() == HOOK_OK);
    usleep(100 * 1000);
    t0 = alt_timing_now_us();
    bus_shutdown();
    assert(alt_timing_now_us() - t0 < 500u * 1000u);
    assert(!g_connector_created && !g_writer_created && !g_timer_created);

    /* Force realtime fallback path: wait_or_stop must still wake promptly. */
#if !defined(__APPLE__)
    g_stop_cond.active = &g_stop_cond.fallback;
    g_stop_cond.ready = 1; /* keep bus_init from replacing fallback */
    assert(bus_init() == HOOK_OK);
    usleep(100 * 1000);
    t0 = alt_timing_now_us();
    bus_shutdown();
    assert(alt_timing_now_us() - t0 < 500u * 1000u);
    assert(!g_connector_created && !g_writer_created && !g_timer_created);
    g_stop_cond.ready = 0;
#endif
}

int main(void) {
    alarm(15); /* fail a stuck reconnect test instead of hanging the suite */
    signal(SIGPIPE, SIG_IGN);
    cache_allocation_failure();
    snapshot_failure();
    reused_descriptor();
    snapshot_never_overtaken();
    queued_before_snapshot();
    rgd_lane_clear_preserved();
    pub_seq_survives_tx_seq_reset();
    shutdown_is_prompt();
    frame_dispose(&g_types[EVT_COVERART].last);
    g_types[EVT_COVERART].has_last = false;
    alarm(0);
    puts("bus_transport_test: cache OOM, short writes, failed replay, recv wakeup, reused fd, snapshot order and prompt shutdown PASS");
    return 0;
}
