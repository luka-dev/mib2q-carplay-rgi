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

    dial_begin(&g_state, PEER_IPHONE);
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
    dial_begin(&g_state, PEER_IPHONE);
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
    dial_begin(&g_state, PEER_IPHONE);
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

    dial_begin(&g_state, PEER_IPHONE);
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

    dial_begin(&g_state, PEER_IPHONE);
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

    dial_begin(&g_state, PEER_IPHONE); /* deadline = 112 */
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

    dial_begin(&g_state, PEER_IPHONE);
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
    dial_begin(&g_state, PEER_IPHONE);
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
    dial_begin(&g_state, PEER_IPHONE); /* deadline = 112 */
    g_state.active = &g_state.channel;
    g_now_sec = 112;
    dial_tick(&g_state);
    assert(g_state.dial_cancelled == 1);
    assert(g_state.diag_count == 0);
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
    dial_begin(&g_state, PEER_IPHONE);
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

    dial_begin(&g_state, PEER_IPHONE);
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
    dial_begin(&g_state, PEER_IPHONE);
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

int main(int argc, char **argv) {
    test_sdp_busy_retries_then_opens();
    test_sdp_transient_error_retries_and_succeeds();
    test_android_clean_empty_sdp_stops_immediately();
    test_rf_open_busy_retries_without_resdp();
    test_cancel_during_open_retry_releases_cmgr();
    test_deadline_expiry_while_busy_aborts_cleanly();
    test_inbound_connect_during_open_retry_cancels_dial();
    test_async_cmgr_failure_and_inbound_deadline_diag();
    u8 trace[24];
    test_rfcomm_delayed_disconnect(trace);
    test_rfcomm_lost_disconnect(trace + 8);
    test_rfcomm_tx_stall_with_callback(trace + 16);
    test_inbound_retirement_and_close_guards();
    if (argc == 2 && strcmp(argv[1], "--bridge-trace") == 0)
        return fwrite(trace, 1, sizeof(trace), stdout) == sizeof(trace) ? 0 : 1;
    puts("graft test_dial_retry: PASS (12 scenarios, including event 4 loss/delay, event 6 timeout, and close/retirement guards)");
    return 0;
}
