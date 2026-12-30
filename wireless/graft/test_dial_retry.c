/* Host 32-bit C unit test for graft.c outbound dial retry state machine.
 * Exercises real dial_begin / dial_tick / dial_sdp_callback / graft_rf_callback
 * against mocked Blue SDK CMGR / SDP / RFCOMM callbacks under ASan + UBSan.
 *
 * Build & run:
 *   clang -m32 -O1 -g -Wall -Wextra -fsanitize=address,undefined \
 *       -DMHI2Q_GRAFT_DYNAMIC -DMHI2Q_GRAFT_HOST_TEST \
 *       wireless/graft/test_dial_retry.c -o /tmp/test_dial_retry && /tmp/test_dial_retry
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "graft.c"

static struct GraftState g_state;
static u8 g_remote[0x60];
static u32 g_now_sec = 100;

static int g_cmgr_create_calls = 0;
static int g_cmgr_remove_calls = 0;
static int g_sdp_calls = 0;
static int g_sdp_busy_remaining = 0;
static u8 *g_last_sdp_query = NULL;
static int g_rf_open_calls = 0;
static int g_rf_open_busy_remaining = 0;
static u8 g_rf_open_channel = 0;
static int g_rf_disconnect_calls = 0;
static int g_rf_accept_calls = 0;
static int g_rf_accept_last = -1;
static int g_rf_credit_calls = 0;
static int g_rf_owned = 1;

static const u8 PEER_IPHONE[6] = {0x54, 0xd4, 0xa9, 0x52, 0xe2, 0xf8};
static const u8 LOCAL_MMI[6]   = {0x3e, 0x64, 0x56, 0xad, 0xdc, 0x2c};

/* iPhone SDP response: Attribute 0x0004 ProtocolDescriptorList -> RFCOMM ch 11 (0x0b) */
static const u8 IPHONE_SDP_RSP[24] = {
    0x00, 0x15, 0x35, 0x13, 0x35, 0x11, 0x09, 0x00,
    0x04, 0x35, 0x0c, 0x35, 0x03, 0x19, 0x01, 0x00,
    0x35, 0x05, 0x19, 0x00, 0x03, 0x08, 0x0b, 0x00
};
/* Android / non-iAP2 SDP response: empty sequence 35 00, continuation 00 */
static const u8 ANDROID_SDP_RSP[5] = {0x00, 0x02, 0x35, 0x00, 0x00};

static int mock_clock_gettime(int clk_id, void *ts_out) {
    (void)clk_id;
    u32 *ts = (u32 *)ts_out;
    ts[0] = g_now_sec;
    ts[1] = 0;
    return 0;
}

static int mock_cmgr_create_link(void *handler, const u8 *addr) {
    (void)handler;
    (void)addr;
    g_cmgr_create_calls++;
    return 2; /* BT_STATUS_PENDING */
}

static int mock_cmgr_remove_link(void *handler) {
    (void)handler;
    g_cmgr_remove_calls++;
    return 0;
}

static void *mock_cmgr_remote(void *handler) {
    (void)handler;
    return g_remote;
}

static u8 mock_sdp_query(void *query, u8 mode) {
    (void)mode;
    g_sdp_calls++;
    g_last_sdp_query = (u8 *)query;
    if (g_sdp_busy_remaining > 0) {
        g_sdp_busy_remaining--;
        return 5; /* BT_STATUS_BUSY */
    }
    return 2; /* BT_STATUS_PENDING */
}

static u8 mock_rf_open(void *remote, u8 channel, void *client, u8 sec) {
    (void)remote;
    (void)client;
    (void)sec;
    g_rf_open_calls++;
    g_rf_open_channel = channel;
    if (g_rf_open_busy_remaining > 0) {
        g_rf_open_busy_remaining--;
        return 5; /* BT_STATUS_BUSY */
    }
    return 2; /* BT_STATUS_PENDING */
}

static int mock_rf_owned(void *client) {
    (void)client;
    return g_rf_owned;
}

static int mock_rf_disconnect(void *client) {
    (void)client;
    g_rf_disconnect_calls++;
    return 0;
}

static int mock_rf_accept(void *channel, int accept) {
    (void)channel;
    g_rf_accept_calls++;
    g_rf_accept_last = accept;
    return 0;
}

static int mock_rf_credit(void *channel, int credit) {
    (void)channel;
    (void)credit;
    g_rf_credit_calls++;
    return 0;
}

static void mock_sdk_lock(void) {}

static int mock_slogf(int code, int severity, const char *format, ...) {
    (void)code;
    (void)severity;
    (void)format;
    return 0;
}

static void setup_fixture(void) {
    memset(&g_state, 0, sizeof(g_state));
    memset(g_remote, 0, sizeof(g_remote));
    g_now_sec = 100;
    g_cmgr_create_calls = 0;
    g_cmgr_remove_calls = 0;
    g_sdp_calls = 0;
    g_sdp_busy_remaining = 0;
    g_last_sdp_query = NULL;
    g_rf_open_calls = 0;
    g_rf_open_busy_remaining = 0;
    g_rf_open_channel = 0;
    g_rf_disconnect_calls = 0;
    g_rf_accept_calls = 0;
    g_rf_accept_last = -1;
    g_rf_credit_calls = 0;
    g_rf_owned = 1;

    graft_table.state_va = (u32)(uintptr_t)&g_state;
    graft_table.fn_clock_gettime = (u32)(uintptr_t)mock_clock_gettime;
    graft_table.fn_slogf = (u32)(uintptr_t)mock_slogf;
    graft_table.sdk_lock = (u32)(uintptr_t)mock_sdk_lock;
    graft_table.sdk_unlock = (u32)(uintptr_t)mock_sdk_lock;
    graft_table.cmgr_create_link = (u32)(uintptr_t)mock_cmgr_create_link;
    graft_table.cmgr_remove_link = (u32)(uintptr_t)mock_cmgr_remove_link;
    graft_table.cmgr_remote = (u32)(uintptr_t)mock_cmgr_remote;
    graft_table.sdp_query = (u32)(uintptr_t)mock_sdp_query;
    graft_table.rf_open = (u32)(uintptr_t)mock_rf_open;
    graft_table.rf_owned = (u32)(uintptr_t)mock_rf_owned;
    graft_table.rf_accept = (u32)(uintptr_t)mock_rf_accept;
    graft_table.rf_credit = (u32)(uintptr_t)mock_rf_credit;
    graft_table.rf_disconnect = (u32)(uintptr_t)mock_rf_disconnect;

    g_state.dial_registered = 1;
    g_state.bridge_ready = 1;
    memcpy(g_state.local_address, LOCAL_MMI, 6);

    /* Ready, encrypted ACL remote matching PEER_IPHONE */
    g_remote[0x0c] = 1; /* BDS_CONNECTED */
    g_remote[0x26] = 3; /* encrypted/authenticated */
    memcpy(g_remote + 13, PEER_IPHONE, 6);
}

static void fire_sdp_callback(u8 ev0, u8 ev1, const u8 *rsp, u16 rsp_len) {
    assert(g_last_sdp_query != NULL);
    *(const u8 **)(g_last_sdp_query + 0x30) = rsp;
    *(u16 *)(g_last_sdp_query + 0x34) = rsp_len;
    u8 event[16];
    memset(event, 0, sizeof(event));
    event[0] = ev0;
    event[1] = ev1;
    *(void **)(event + 8) = g_last_sdp_query;
    dial_sdp_callback(event);
}

static void test_sdp_busy_retries_then_opens(void) {
    setup_fixture();
    g_sdp_busy_remaining = 3;

    dial_begin(&g_state, PEER_IPHONE, BRIDGE_SERVICE_CARPLAY);
    assert(g_state.dial_phase == DIAL_ACL);
    assert(g_state.dial_held == 1);
    assert(g_cmgr_create_calls == 1);

    /* Attempt 1 at t=100 -> BUSY, backs off to t=101, keeps dial_cmgr held */
    dial_tick(&g_state);
    assert(g_sdp_calls == 1);
    assert(g_state.dial_phase == DIAL_ACL);
    assert(g_state.dial_held == 1);
    assert(g_state.dial_retry_at == 101);
    assert(g_cmgr_remove_calls == 0);

    /* Same second t=100 must NOT spin-call SDP_QUERY */
    dial_tick(&g_state);
    assert(g_sdp_calls == 1);

    /* t=101 -> BUSY #2, t=102 -> BUSY #3 */
    g_now_sec = 101;
    dial_tick(&g_state);
    assert(g_sdp_calls == 2);
    assert(g_state.dial_phase == DIAL_ACL);
    assert(g_state.dial_retry_at == 102);

    g_now_sec = 102;
    dial_tick(&g_state);
    assert(g_sdp_calls == 3);
    assert(g_state.dial_phase == DIAL_ACL);
    assert(g_state.dial_retry_at == 103);
    assert(g_cmgr_remove_calls == 0);

    /* t=103 -> SDP_QUERY returns PENDING (2), enters DIAL_SDP */
    g_now_sec = 103;
    dial_tick(&g_state);
    assert(g_sdp_calls == 4);
    assert(g_state.dial_phase == DIAL_SDP);

    /* iPhone SDP response arrives -> opens RFCOMM channel 11 */
    fire_sdp_callback(0x46, 0, IPHONE_SDP_RSP, sizeof(IPHONE_SDP_RSP));
    assert(g_rf_open_calls == 1);
    assert(g_rf_open_channel == 11);
    assert(g_state.dial_phase == DIAL_OPEN);

    /* Outbound RFCOMM connected (event 2) */
    struct RfEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.code = 2;
    ev.data = g_remote;
    graft_rf_callback(&g_state.client, &ev);
    assert(g_state.active == &g_state.client);
    assert(g_state.connected == 1);
    assert(g_state.dial_phase == DIAL_IDLE);
}

static void test_sdp_transient_error_retries_and_succeeds(void) {
    setup_fixture();
    dial_begin(&g_state, PEER_IPHONE, BRIDGE_SERVICE_CARPLAY);
    dial_tick(&g_state);
    assert(g_sdp_calls == 1);
    assert(g_state.dial_phase == DIAL_SDP);

    /* Transient L2CAP/SDP error (event 0x45, status 1) -> schedules 1s retry */
    fire_sdp_callback(0x45, 1, NULL, 0);
    assert(g_state.dial_phase == DIAL_ACL);
    assert(g_state.dial_retry_at == 101);
    dial_tick(&g_state);
    assert(g_sdp_calls == 1);
    assert(g_cmgr_remove_calls == 0);

    /* At t=101 retries SDP -> succeeds */
    g_now_sec = 101;
    dial_tick(&g_state);
    assert(g_sdp_calls == 2);
    assert(g_state.dial_phase == DIAL_SDP);

    fire_sdp_callback(0x46, 0, IPHONE_SDP_RSP, sizeof(IPHONE_SDP_RSP));
    assert(g_rf_open_calls == 1);
    assert(g_state.dial_phase == DIAL_OPEN);
}

static void test_android_clean_empty_sdp_stops_immediately(void) {
    setup_fixture();
    dial_begin(&g_state, PEER_IPHONE, BRIDGE_SERVICE_CARPLAY);
    dial_tick(&g_state);
    assert(g_sdp_calls == 1);
    assert(g_state.dial_phase == DIAL_SDP);

    /* Clean SDP completion with empty attribute list (Android phone) -> DIAL_IDLE, NO retry */
    fire_sdp_callback(0x46, 0, ANDROID_SDP_RSP, sizeof(ANDROID_SDP_RSP));
    assert(g_state.dial_phase == DIAL_IDLE);
    assert(g_rf_open_calls == 0);
    assert(g_state.diag_count == 1);
    assert(g_state.diag[0].kind == DIAG_DIAL);
    assert(g_state.diag[0].a == DIAL_EV_SDP_EMPTY);

    dial_tick(&g_state);
    assert(g_state.dial_held == 0);
    assert(g_cmgr_remove_calls == 1);

    g_now_sec = 105;
    dial_tick(&g_state);
    assert(g_sdp_calls == 1);
}

static void test_rf_open_busy_retries_without_resdp(void) {
    setup_fixture();
    g_rf_open_busy_remaining = 2;

    dial_begin(&g_state, PEER_IPHONE, BRIDGE_SERVICE_CARPLAY);
    dial_tick(&g_state);
    fire_sdp_callback(0x46, 0, IPHONE_SDP_RSP, sizeof(IPHONE_SDP_RSP));
    assert(g_sdp_calls == 1);
    assert(g_rf_open_calls == 1);
    assert(g_state.dial_phase == DIAL_OPEN_RETRY);
    assert(g_state.dial_channel == 11);
    assert(g_state.dial_retry_at == 101);

    /* Same second: must not spin */
    dial_tick(&g_state);
    assert(g_rf_open_calls == 1);
    assert(g_cmgr_remove_calls == 0);

    /* t=101: RF_OPEN BUSY #2 */
    g_now_sec = 101;
    dial_tick(&g_state);
    assert(g_sdp_calls == 1);
    assert(g_rf_open_calls == 2);
    assert(g_state.dial_phase == DIAL_OPEN_RETRY);
    assert(g_state.dial_retry_at == 102);

    /* t=102: RF_OPEN succeeds -> DIAL_OPEN without re-running SDP */
    g_now_sec = 102;
    dial_tick(&g_state);
    assert(g_sdp_calls == 1);
    assert(g_rf_open_calls == 3);
    assert(g_rf_open_channel == 11);
    assert(g_state.dial_phase == DIAL_OPEN);
    assert(g_state.diag_count == 3);
    assert(g_state.diag[0].kind == DIAG_DIAL && g_state.diag[0].a == DIAL_EV_RF_OPEN && g_state.diag[0].d == 1);
    assert(g_state.diag[2].kind == DIAG_DIAL && g_state.diag[2].a == DIAL_EV_RF_OPEN && g_state.diag[2].c == 2);
}

static void test_cancel_during_open_retry_releases_cmgr(void) {
    setup_fixture();
    g_rf_open_busy_remaining = 5;

    dial_begin(&g_state, PEER_IPHONE, BRIDGE_SERVICE_CARPLAY);
    dial_tick(&g_state);
    fire_sdp_callback(0x46, 0, IPHONE_SDP_RSP, sizeof(IPHONE_SDP_RSP));
    assert(g_state.dial_phase == DIAL_OPEN_RETRY);

    /* Simulated FRAME_CONNECT_CANCEL */
    g_state.dial_cancelled = 1;
    dial_tick(&g_state);
    assert(g_state.dial_phase == DIAL_IDLE);
    assert(g_state.dial_held == 0);
    assert(g_cmgr_remove_calls == 1);
}

static void test_deadline_expiry_while_busy_aborts_cleanly(void) {
    setup_fixture();
    g_sdp_busy_remaining = 100;

    dial_begin(&g_state, PEER_IPHONE, BRIDGE_SERVICE_CARPLAY); /* deadline = 112 */
    for (u32 t = 100; t < 111; t++) {
        g_now_sec = t;
        dial_tick(&g_state);
        assert(g_state.dial_phase == DIAL_ACL);
        assert(g_state.dial_held == 1);
    }
    /* At t=111: now + 1u == deadline (112), no room for another retry -> aborts cleanly */
    g_now_sec = 111;
    dial_tick(&g_state);
    assert(g_state.dial_phase == DIAL_IDLE);
    assert(g_state.dial_held == 0);
    assert(g_cmgr_remove_calls == 1);
}

static void test_inbound_connect_during_open_retry_cancels_dial(void) {
    setup_fixture();
    g_rf_open_busy_remaining = 5;

    dial_begin(&g_state, PEER_IPHONE, BRIDGE_SERVICE_CARPLAY);
    dial_tick(&g_state);
    fire_sdp_callback(0x46, 0, IPHONE_SDP_RSP, sizeof(IPHONE_SDP_RSP));
    assert(g_state.dial_phase == DIAL_OPEN_RETRY);

    /* iPhone opens inbound RFCOMM on &g_state.channel while outbound waits in DIAL_OPEN_RETRY */
    struct RfEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.code = 2;
    ev.data = g_remote;
    graft_rf_callback(&g_state.channel, &ev);
    assert(g_state.active == &g_state.channel);
    assert(g_state.dial_cancelled == 1);

    dial_tick(&g_state);
    assert(g_state.dial_phase == DIAL_IDLE);
    assert(g_state.dial_held == 0);
    assert(g_cmgr_remove_calls == 1);
    assert(g_rf_disconnect_calls == 0);
}

static void test_async_cmgr_failure_and_inbound_deadline_diag(void) {
    /* 1. Async ACL/page-timeout in dial_cmgr_callback pushes DIAL_EV_CMGR_FAIL once. */
    setup_fixture();
    dial_begin(&g_state, PEER_IPHONE, BRIDGE_SERVICE_CARPLAY);
    assert(g_state.dial_phase == DIAL_ACL);
    g_state.dial_cmgr.bytes[0x10] = 0x04; /* page timeout */
    dial_cmgr_callback(&g_state.dial_cmgr, 1u, 1);
    assert(g_state.dial_cancelled == 1);
    assert(g_state.diag_count == 1);
    assert(g_state.diag[0].kind == DIAG_DIAL);
    assert(g_state.diag[0].a == DIAL_EV_CMGR_FAIL);
    assert(g_state.diag[0].b == 1u);
    assert(g_state.diag[0].d == 0x04u);
    /* Duplicate callback does not spam */
    dial_cmgr_callback(&g_state.dial_cmgr, 3u, 0);
    assert(g_state.diag_count == 1);

    /* 2. Inbound RFCOMM arriving on the exact deadline second must NOT log DIAL_EV_TIMEOUT. */
    setup_fixture();
    dial_begin(&g_state, PEER_IPHONE, BRIDGE_SERVICE_CARPLAY); /* deadline = 112 */
    g_state.active = &g_state.channel;
    g_now_sec = 112;
    dial_tick(&g_state);
    assert(g_state.dial_cancelled == 1);
    assert(g_state.diag_count == 0);
}

static int g_open_rc = -1;
static const char *g_open_path = NULL;
static int g_close_calls = 0;
static int g_register_rc = 0;
static int g_register_calls = 0;
static int g_deregister_calls = 0;
static int g_sdp_add_rc = 0;
static int g_sdp_remove_calls = 0;

static int mock_open64(const char *path, int flags, ...) {
    (void)flags;
    g_open_path = path;
    return g_open_rc;
}
static int mock_close(int fd) { (void)fd; g_close_calls++; return 0; }
static int mock_rf_register(void *channel, u8 *granted, u16 unused) {
    (void)channel; (void)unused;
    g_register_calls++;
    if (g_register_rc == 0) *granted = 7;
    return g_register_rc;
}
static int mock_rf_deregister(void *channel, u8 *granted) {
    (void)channel; (void)granted;
    g_deregister_calls++;
    return 0;
}
static int mock_sdp_add(void *record) { (void)record; return g_sdp_add_rc; }
static int mock_sdp_remove(void *record) { (void)record; g_sdp_remove_calls++; return 0; }

static void setup_aa_fixture(void) {
    setup_fixture();
    g_open_rc = 5;
    g_open_path = NULL;
    g_close_calls = g_register_calls = g_deregister_calls = g_sdp_remove_calls = 0;
    g_register_rc = g_sdp_add_rc = 0;
    graft_table.fn_open64 = (u32)(uintptr_t)mock_open64;
    graft_table.fn_close = (u32)(uintptr_t)mock_close;
    graft_table.rf_register = (u32)(uintptr_t)mock_rf_register;
    graft_table.rf_deregister = (u32)(uintptr_t)mock_rf_deregister;
    graft_table.sdp_add = (u32)(uintptr_t)mock_sdp_add;
    graft_table.sdp_remove = (u32)(uintptr_t)mock_sdp_remove;
}

/* Wireless Android Auto is registered only when its file exists, and any
 * failure leaves nothing behind. */
static void test_aa_registration_is_opt_in(void) {
    setup_aa_fixture();
    g_open_rc = -1;
    aa_register(&g_state);
    assert(strcmp(g_open_path, "/mnt/persist/carplay/aa_wireless.on") == 0);
    assert(g_register_calls == 0 && g_state.aa_registered == 0 && g_close_calls == 0);

    setup_aa_fixture();
    aa_register(&g_state);
    assert(g_close_calls == 1 && g_state.aa_registered == 1);
    assert(g_state.aa_granted_channel == 7 && g_state.aa_protocol[13] == 7);
    assert(memcmp(g_state.aa_service_class, aa_phone_query, 19) == 0);
    aa_unregister(&g_state);
    aa_unregister(&g_state);
    assert(g_sdp_remove_calls == 1 && g_deregister_calls == 1);

    setup_aa_fixture();
    g_register_rc = 3;
    aa_register(&g_state);
    assert(g_state.aa_registered == 0 && g_deregister_calls == 0);

    setup_aa_fixture();
    g_sdp_add_rc = 18;
    aa_register(&g_state);
    assert(g_state.aa_registered == 0 && g_deregister_calls == 1);
}

static void test_dial_query_follows_service(void) {
    setup_fixture();
    dial_begin(&g_state, PEER_IPHONE, BRIDGE_SERVICE_CARPLAY);
    dial_tick(&g_state);
    assert(*(const u8 **)(g_state.query.bytes + 0x10) == phone_query);

    setup_fixture();
    dial_begin(&g_state, PEER_IPHONE, BRIDGE_SERVICE_AA);
    dial_tick(&g_state);
    assert(*(const u8 **)(g_state.query.bytes + 0x10) == aa_phone_query);
    assert(*(u16 *)(g_state.query.bytes + 0x14) == sizeof(aa_phone_query));

    /* Same phone, other application: queued, then dialled with its service. */
    dial_begin(&g_state, PEER_IPHONE, BRIDGE_SERVICE_CARPLAY);
    assert(g_state.dial_pending == 1 && g_state.dial_service == BRIDGE_SERVICE_AA);
    g_state.dial_cancelled = 1;
    fire_sdp_callback(0x46, 0, IPHONE_SDP_RSP, sizeof(IPHONE_SDP_RSP));
    dial_tick(&g_state);
    assert(g_state.dial_pending == 0 && g_state.dial_phase == DIAL_ACL);
    assert(g_state.dial_service == BRIDGE_SERVICE_CARPLAY);
    dial_tick(&g_state);
    assert(*(const u8 **)(g_state.query.bytes + 0x10) == phone_query);
}

/* Every frame of a link names its application, and only CarPlay takes the
 * extra ACL hold. */
static void check_inbound(struct RfChannel *channel, u8 service, int holds) {
    static const u8 payload[3] = {1, 2, 3};
    struct RfEvent event;
    u8 header[8];
    setup_aa_fixture();
    g_state.cmgr_registered = 1;

    memset(&event, 0, sizeof(event));
    event.code = 1;
    event.data = g_remote;
    graft_rf_callback(channel, &event);
    assert(g_cmgr_create_calls == holds);
    event.code = 2;
    graft_rf_callback(channel, &event);
    assert(g_cmgr_create_calls == holds && g_state.active == channel);
    assert(g_state.active_service == service);
    event.code = 5;
    event.data = (void *)(uintptr_t)payload;
    event.length = sizeof(payload);
    graft_rf_callback(channel, &event);
    memset(&event, 0, sizeof(event));
    event.code = 4;
    graft_rf_callback(channel, &event);
    assert(g_cmgr_remove_calls == holds);

    assert(g_state.queue_count == 3);
    for (u32 i = 0; i < 3; ++i) {
        frame_header(header, &g_state.queue[i]);
        assert(header[0] == i + 1u && header[1] == service);
    }
}

static void test_inbound_frames_name_the_service(void) {
    check_inbound(&g_state.channel, BRIDGE_SERVICE_CARPLAY, 1);
    check_inbound(&g_state.aa_channel, BRIDGE_SERVICE_AA, 0);
}

/* A link dialled for Android Auto is reported as such. */
static void test_outbound_frames_name_the_service(void) {
    struct RfEvent event;
    setup_fixture();
    dial_begin(&g_state, PEER_IPHONE, BRIDGE_SERVICE_AA);
    dial_tick(&g_state);
    fire_sdp_callback(0x46, 0, IPHONE_SDP_RSP, sizeof(IPHONE_SDP_RSP));
    assert(g_state.dial_phase == DIAL_OPEN);
    memset(&event, 0, sizeof(event));
    event.code = 2;
    event.data = g_remote;
    graft_rf_callback(&g_state.client, &event);
    assert(g_state.active == &g_state.client);
    assert(g_state.queue[0].type == FRAME_CONNECTED);
    assert(g_state.queue[0].service == BRIDGE_SERVICE_AA);
}

static void set_rfcomm_open(struct RfChannel *channel, u32 generation) {
    g_state.active = channel;
    g_state.connected = 1;
    g_state.generation = generation;
    g_state.tx_busy = 1;
}

static void test_rfcomm_delayed_disconnect(u8 trace[8]) {
    setup_fixture();
    set_rfcomm_open(&g_state.client, 1);
    struct DiagBudget budget = {0};
    disconnect_generation(&g_state, 1, FRAME_DISCONNECTED, &budget);
    assert(g_rf_disconnect_calls == 1 && g_state.queue_count == 0);

    g_now_sec += 4; /* Event 4 exceeds the old daemon's 1.5s redial delay. */
    expire_disconnect(&g_state, &budget);
    assert(g_state.active == &g_state.client && g_state.queue_count == 0);
    struct RfEvent event = { .code = 4 };
    graft_rf_callback(&g_state.client, &event);
    assert(!g_state.active && !g_state.tx_busy && !g_state.retired_channels);
    assert(g_state.queue_count == 1 && g_state.queue[0].type == FRAME_DISCONNECTED);
    frame_header(trace, &g_state.queue[0]);
    dial_begin(&g_state, PEER_IPHONE, BRIDGE_SERVICE_CARPLAY);
    assert(g_cmgr_create_calls == 1);
}

static void test_rfcomm_lost_disconnect(u8 trace[8]) {
    setup_fixture();
    set_rfcomm_open(&g_state.client, 3);
    struct DiagBudget budget = {0};
    g_now_sec = 104;
    expire_transmit(&g_state, 3, 100, &budget);
    assert(g_rf_disconnect_calls == 0);
    g_now_sec = 105;
    expire_transmit(&g_state, 3, 100, &budget);
    assert(g_rf_disconnect_calls == 1 && g_state.disconnect_kind == FRAME_TX_STALLED);
    assert(g_state.queue_count == 0);

    g_now_sec = 110;
    expire_disconnect(&g_state, &budget);
    expire_disconnect(&g_state, &budget);
    assert(g_rf_disconnect_calls == 1 && g_state.queue_count == 1);
    assert(g_state.queue[0].type == FRAME_TX_STALLED);
    assert(!g_state.active && !g_state.tx_busy && g_state.retired_channels == RETIRED_OUTBOUND);
    frame_header(trace, &g_state.queue[0]);

    dial_begin(&g_state, PEER_IPHONE, BRIDGE_SERVICE_CARPLAY);
    assert(g_state.dial_pending && g_cmgr_create_calls == 0);
    reap_retired_channels(&g_state);
    dial_tick(&g_state);
    assert(g_state.dial_pending && g_cmgr_create_calls == 0);
    set_rfcomm_open(&g_state.channel, 5);
    struct RfEvent completion = { .code = 6, .data = &g_state.client_tx_packet };
    graft_rf_callback(&g_state.client, &completion);
    assert(g_state.tx_busy); /* Old TX completion cannot retire the new packet. */
    struct RfEvent closed = { .code = 4 };
    graft_rf_callback(&g_state.client, &closed);
    assert(g_state.active == &g_state.channel && g_state.generation == 5 && g_state.queue_count == 1);
    assert(!g_state.retired_channels);

    /* Same timeout without even a late event 4. Once the SDK lets go, the
     * queued redial can use the client storage again. */
    setup_fixture();
    set_rfcomm_open(&g_state.client, 3);
    disconnect_generation(&g_state, 3, FRAME_TX_STALLED, &budget);
    g_now_sec += DISCONNECT_TIMEOUT_SECONDS;
    expire_disconnect(&g_state, &budget);
    dial_begin(&g_state, PEER_IPHONE, BRIDGE_SERVICE_CARPLAY);
    g_rf_owned = 0;
    reap_retired_channels(&g_state);
    dial_tick(&g_state);
    assert(!g_state.retired_channels && !g_state.dial_pending && g_cmgr_create_calls == 1);
}

static void test_rfcomm_tx_stall_with_callback(u8 trace[8]) {
    setup_fixture();
    set_rfcomm_open(&g_state.channel, 7);
    struct DiagBudget budget = {0};
    struct RfEvent sent = { .code = 6, .data = &g_state.tx_packet };
    g_now_sec = 105;
    graft_rf_callback(&g_state.channel, &sent);
    expire_transmit(&g_state, 7, 100, &budget);
    assert(!g_rf_disconnect_calls);
    g_state.tx_busy = 1;
    expire_transmit(&g_state, 7, 100, &budget);
    struct RfEvent closed = { .code = 4 };
    graft_rf_callback(&g_state.channel, &closed);
    assert(g_rf_disconnect_calls == 1 && g_state.queue_count == 1);
    assert(g_state.queue[0].type == FRAME_TX_STALLED && !g_state.retired_channels);
    frame_header(trace, &g_state.queue[0]);
}

static void test_inbound_retirement_and_close_guards(void) {
    setup_fixture();
    set_rfcomm_open(&g_state.channel, 11);
    struct DiagBudget budget = {0};

    /* FRAME_TX_STALLED must be ignored when tx_busy is 0. */
    g_state.tx_busy = 0;
    disconnect_generation(&g_state, 11, FRAME_TX_STALLED, &budget);
    assert(g_rf_disconnect_calls == 0 && g_state.disconnect_kind == 0);

    /* Event 6 must discriminate tx_packet (inbound) vs client_tx_packet (outbound). */
    g_state.tx_busy = 1;
    struct RfEvent wrong_pkt = { .code = 6, .data = &g_state.client_tx_packet };
    graft_rf_callback(&g_state.channel, &wrong_pkt);
    assert(g_state.tx_busy == 1);
    struct RfEvent right_pkt = { .code = 6, .data = &g_state.tx_packet };
    graft_rf_callback(&g_state.channel, &right_pkt);
    assert(g_state.tx_busy == 0);

    /* Active channel accepts credits before disconnect starts. */
    replenish_credit(&g_state, FRAME_DATA, 11);
    assert(g_rf_credit_calls == 1);

    /* Duplicate disconnect_generation while closing must be a no-op. */
    disconnect_generation(&g_state, 11, FRAME_DISCONNECTED, &budget);
    assert(g_rf_disconnect_calls == 1 && g_state.disconnect_kind == FRAME_DISCONNECTED);
    g_state.tx_busy = 1;
    disconnect_generation(&g_state, 11, FRAME_TX_STALLED, &budget);
    assert(g_rf_disconnect_calls == 1 && g_state.disconnect_kind == FRAME_DISCONNECTED);

    /* While closing: event 5 data is dropped and credits are not replenished. */
    u8 payload[4] = {1, 2, 3, 4};
    struct RfEvent data_ev = { .code = 5, .data = payload, .length = 4 };
    graft_rf_callback(&g_state.channel, &data_ev);
    assert(g_state.queue_count == 0);
    replenish_credit(&g_state, FRAME_DATA, 11);
    replenish_credit(&g_state, FRAME_CONNECTED, 11);
    assert(g_rf_credit_calls == 1);

    /* Timeout retires the inbound channel and resets disconnect_kind + tx_busy. */
    g_now_sec += DISCONNECT_TIMEOUT_SECONDS;
    expire_disconnect(&g_state, &budget);
    assert(!g_state.active && !g_state.disconnect_kind && !g_state.tx_busy);
    assert(g_state.retired_channels == RETIRED_INBOUND);
    assert(g_state.queue_count == 1 && g_state.queue[0].type == FRAME_DISCONNECTED);

    /* While RETIRED_INBOUND: event 1 rejects (accept=0) and event 2 disconnects without attaching. */
    struct RfEvent ev1 = { .code = 1, .data = g_remote };
    graft_rf_callback(&g_state.channel, &ev1);
    assert(g_rf_accept_calls == 1 && g_rf_accept_last == 0);
    struct RfEvent ev2 = { .code = 2, .data = g_remote };
    graft_rf_callback(&g_state.channel, &ev2);
    assert(!g_state.active && g_rf_disconnect_calls == 2);

    /* Reaping respects RF_OWNED: stays retired while owned, clears once released. */
    g_rf_owned = 1;
    reap_retired_channels(&g_state);
    assert(g_state.retired_channels == RETIRED_INBOUND);
    g_rf_owned = 0;
    reap_retired_channels(&g_state);
    assert(g_state.retired_channels == 0);

    /* After reaping, a fresh inbound open is accepted and event 5 data flows again. */
    graft_rf_callback(&g_state.channel, &ev1);
    assert(g_rf_accept_calls == 2 && g_rf_accept_last == 1);
    graft_rf_callback(&g_state.channel, &ev2);
    assert(g_state.active == &g_state.channel && g_state.disconnect_kind == 0);
    u32 before_data = g_state.queue_count;
    graft_rf_callback(&g_state.channel, &data_ev);
    assert(g_state.queue_count == before_data + 1);

    /* Symmetric check for outbound client_tx_packet vs tx_packet on event 6. */
    setup_fixture();
    set_rfcomm_open(&g_state.client, 13);
    struct RfEvent wrong_out = { .code = 6, .data = &g_state.tx_packet };
    graft_rf_callback(&g_state.client, &wrong_out);
    assert(g_state.tx_busy == 1);
    struct RfEvent right_out = { .code = 6, .data = &g_state.client_tx_packet };
    graft_rf_callback(&g_state.client, &right_out);
    assert(g_state.tx_busy == 0);
}

/* Stall one inbound link until it is retired, then use the other one. */
static void check_retired_neighbour(struct RfChannel *stalled, u8 stalled_service, u32 bit,
                                    struct RfPacket *stalled_packet,
                                    struct RfChannel *other, u8 other_service,
                                    struct RfPacket *other_packet) {
    struct DiagBudget budget = {0};
    struct RfEvent open = { .code = 1, .data = g_remote };
    struct RfEvent connected = { .code = 2, .data = g_remote };
    struct RfEvent closed = { .code = 4 };
    u8 header[8];
    setup_aa_fixture();
    g_state.cmgr_registered = 1;
    assert(channel_tx_packet(&g_state, stalled) == stalled_packet);
    assert(channel_tx_packet(&g_state, other) == other_packet);
    assert(channel_tx_data(&g_state, stalled) != channel_tx_data(&g_state, other));

    graft_rf_callback(stalled, &open);
    graft_rf_callback(stalled, &connected);
    u32 generation = g_state.generation;
    g_state.tx_busy = 1;
    g_now_sec += TX_TIMEOUT_SECONDS;
    expire_transmit(&g_state, generation, g_now_sec - TX_TIMEOUT_SECONDS, &budget);
    g_now_sec += DISCONNECT_TIMEOUT_SECONDS;
    expire_disconnect(&g_state, &budget);
    assert(!g_state.active && g_state.retired_channels == bit);
    assert(g_cmgr_remove_calls == g_cmgr_create_calls);
    assert(g_state.queue_count == 2);
    frame_header(header, &g_state.queue[1]);
    assert(header[0] == FRAME_TX_STALLED && header[1] == stalled_service);

    /* The stalled channel stays closed, the other one opens as usual. */
    graft_rf_callback(stalled, &open);
    assert(g_rf_accept_last == 0);
    graft_rf_callback(other, &open);
    assert(g_rf_accept_last == 1);
    graft_rf_callback(other, &connected);
    assert(g_state.active == other && g_state.active_service == other_service);
    int holds = g_cmgr_create_calls - g_cmgr_remove_calls;
    assert(holds == (other_service == BRIDGE_SERVICE_CARPLAY));

    /* Late events of the stalled link change nothing for the new one. */
    g_state.tx_busy = 1;
    struct RfEvent sent = { .code = 6, .data = stalled_packet };
    graft_rf_callback(stalled, &sent);
    graft_rf_callback(other, &sent);
    assert(g_state.tx_busy == 1);
    reap_retired_channels(&g_state);
    assert(g_state.retired_channels == bit);
    graft_rf_callback(stalled, &closed);
    assert(!g_state.retired_channels && g_state.active == other && g_state.tx_busy == 1);
    assert(g_cmgr_create_calls - g_cmgr_remove_calls == holds);
    sent.data = other_packet;
    graft_rf_callback(other, &sent);
    assert(g_state.tx_busy == 0);

    /* Without a late event 4, the channel comes back once the SDK lets go. */
    g_state.retired_channels = bit;
    g_rf_owned = 0;
    reap_retired_channels(&g_state);
    assert(!g_state.retired_channels);
}

static void test_stalled_aa_link_leaves_carplay_alone(void) {
    check_retired_neighbour(&g_state.aa_channel, BRIDGE_SERVICE_AA, RETIRED_AA,
                            &g_state.aa_tx_packet,
                            &g_state.channel, BRIDGE_SERVICE_CARPLAY, &g_state.tx_packet);
}

static void test_stalled_carplay_link_leaves_aa_alone(void) {
    check_retired_neighbour(&g_state.channel, BRIDGE_SERVICE_CARPLAY, RETIRED_INBOUND,
                            &g_state.tx_packet,
                            &g_state.aa_channel, BRIDGE_SERVICE_AA, &g_state.aa_tx_packet);
}

int main(int argc, char **argv) {
    test_sdp_busy_retries_then_opens();
    test_sdp_transient_error_retries_and_succeeds();
    test_android_clean_empty_sdp_stops_immediately();
    test_rf_open_busy_retries_without_resdp();
    test_cancel_during_open_retry_releases_cmgr();
    test_deadline_expiry_while_busy_aborts_cleanly();
    test_inbound_connect_during_open_retry_cancels_dial();
    test_async_cmgr_failure_and_inbound_deadline_diag();
    test_aa_registration_is_opt_in();
    test_dial_query_follows_service();
    test_inbound_frames_name_the_service();
    test_outbound_frames_name_the_service();
    u8 trace[24];
    test_rfcomm_delayed_disconnect(trace);
    test_rfcomm_lost_disconnect(trace + 8);
    test_rfcomm_tx_stall_with_callback(trace + 16);
    test_inbound_retirement_and_close_guards();
    test_stalled_aa_link_leaves_carplay_alone();
    test_stalled_carplay_link_leaves_aa_alone();
    if (argc == 2 && strcmp(argv[1], "--bridge-trace") == 0)
        return fwrite(trace, 1, sizeof(trace), stdout) == sizeof(trace) ? 0 : 1;
    puts("graft test_dial_retry: PASS (18 scenarios, including event 4 loss/delay, event 6 timeout, close/retirement guards, and Android Auto next to CarPlay)");
    return 0;
}
