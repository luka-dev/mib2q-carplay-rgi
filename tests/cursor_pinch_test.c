#define CURSOR_PINCH_TESTING 1
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../hook/touch_cursor/pinch.c"

/* Exercise in-place Eso_TouchScreen transducer-indexed 129-byte upgrade,
 * 5->10 byte single-touch promotion, pass-through for non-touchscreen HIDs,
 * and 2-contact pinch lifecycle (slot 0 = index 0, slot 1 = index 1). */
static int posts, retained, released, desc_sets, ready_publishes;
static uint32_t last_ready_token;
static uint8_t observed[16];
static size_t observed_len;
static void *observed_dev;

static int fake_touch_dev, fake_knob_dev;
static int fake_list_obj, fake_old_desc, fake_new_desc;

static ref mock_devices(int *err) { if (err) *err = 0; return &fake_list_obj; }
static int mock_count(ref a) { assert(a == &fake_list_obj); return 2; }
static ref mock_at(ref a, int i) {
    assert(a == &fake_list_obj);
    return i == 0 ? (ref)&fake_knob_dev : (ref)&fake_touch_dev;
}
static ref mock_string(ref alloc, const char *s, uint32_t enc) {
    (void)alloc; (void)enc;
    return (ref)s;
}
static ref mock_data(ref alloc, const uint8_t *b, int len) {
    (void)alloc;
    assert(len == 129);
    assert(b[0] == 0x05 && b[1] == 0x0d && b[2] == 0x09 && b[3] == 0x04);
    assert(b[12] == 0x09 && b[13] == 0x38); /* Transducer Index */
    return &fake_new_desc;
}
static int mock_data_len(ref d) { return d == &fake_old_desc ? 61 : 129; }
static ref mock_copy(ref d, ref k, ref q, int *err) {
    (void)q; if (err) *err = 0;
    const char *ks = (const char *)k;
    if (strcmp(ks, "name") == 0) {
        return d == &fake_touch_dev ? (ref)"Eso_TouchScreen" : (ref)"Eso_Knob";
    }
    if (strcmp(ks, "hidDescriptor") == 0) {
        return &fake_old_desc;
    }
    return NULL;
}
static int mock_set(ref d, ref k, ref q, ref v) {
    (void)q;
    assert(d == &fake_touch_dev && strcmp((const char *)k, "hidDescriptor") == 0 && v == &fake_new_desc);
    desc_sets++;
    return 0;
}
static unsigned char mock_equal(ref a, ref b) {
    return strcmp((const char *)a, (const char *)b) == 0 ? 1 : 0;
}
static ref mock_retain(ref o) { if (o == &fake_touch_dev) retained++; return o; }
static void mock_release(ref o) { if (o == &fake_touch_dev) released++; }

static int post(ref d, const void *p, size_t size) {
    assert(size <= sizeof(observed));
    observed_dev = d;
    observed_len = size;
    memcpy(observed, p, size);
    posts++;
    return 0;
}

void bus_set_sticky(uint16_t t, bool s) { (void)t; (void)s; }
hook_result_t bus_on(uint16_t t, bus_handler_t h, void *c) { (void)t; (void)h; (void)c; return HOOK_OK; }
void bus_off(uint16_t t) { (void)t; }
static int fail_bus_send;
hook_result_t bus_send(uint16_t t, uint8_t f, const uint8_t *p, uint32_t n) {
    assert(t == PINCH_READY && f == (BUS_FLAG_BINARY | BUS_FLAG_STICKY) && n == 4 && p);
    if (fail_bus_send) return HOOK_ERR_BUSY;
    last_ready_token = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
    ready_publishes++;
    return HOOK_OK;
}

/* Feed captured Java payloads without synthesizing or repairing gesture edges. */
static int replay_java(const char *path) {
    FILE *f = fopen(path, "rb");
    assert(f);
    uint8_t p[13];
    size_t n;
    while ((n = fread(p, 1, sizeof(p), f)) != 0) {
        assert(n == sizeof(p));
        command(PINCH_INPUT, BUS_FLAG_BINARY, p, sizeof(p), NULL);
    }
    assert(!ferror(f));
    fclose(f);
    printf("HID posts=%d held=%d\n", posts, (int)held);
    return posts >= 3 && !held && observed[0] == 0 && observed[5] == 1 ? 0 : 1;
}

int main(int argc, char **argv) {
    api.devices    = mock_devices;
    api.count      = mock_count;
    api.at         = mock_at;
    api.string     = mock_string;
    api.data       = mock_data;
    api.data_len   = mock_data_len;
    api.copy       = mock_copy;
    api.set        = mock_set;
    api.post       = post;
    api.equal      = mock_equal;
    api.retain     = mock_retain;
    api.release    = mock_release;
    token = 0x01020303;
    ready = true;

    /* 1. Pre-SETUP /info #1 (session == NULL!) upgrades Eso_TouchScreen in-place to 129 B
     *    without advertising a nonzero READY token before a session owns it. */
    cursor_pinch_prepare(NULL);
    assert(device == &fake_touch_dev && g_upgraded_dev == &fake_touch_dev);
    assert(desc_sets == 1 && retained == 1 && released == 0);
    assert(token == 0x01020304 && owner == NULL && last_ready_token == 0 && ready_publishes == 1);

    /* Calling prepare again with real session binds owner without re-upgrading descriptor. */
    int fake_session = 0;
    cursor_pinch_prepare(&fake_session);
    assert(desc_sets == 1 && owner == &fake_session && retained == 2 && released == 1);
    assert(last_ready_token == 0x01020304 && ready_publishes == 2);
    if (argc == 2) return replay_java(argv[1]);

    /* 2. Stock 5-byte single-touch report on Eso_TouchScreen is promoted to 10-byte transducer-indexed report. */
    uint8_t single_down[] = { 1, 100, 0, 17, 0 };
    uint8_t expect_down[] = { 0xC0, 100, 0, 17, 0, 0x01, 0, 0, 0, 0 };
    assert(cursor_pinch_intercept_post(&fake_touch_dev, single_down, 5, post) == 0);
    assert(posts == 1 && observed_dev == &fake_touch_dev && observed_len == 10 && memcmp(observed, expect_down, 10) == 0);

    uint8_t single_up[] = { 0, 100, 0, 17, 0 };
    uint8_t expect_up[] = { 0x00, 100, 0, 17, 0, 0x01, 0, 0, 0, 0 };
    assert(cursor_pinch_intercept_post(&fake_touch_dev, single_up, 5, post) == 0);
    assert(posts == 2 && observed_len == 10 && memcmp(observed, expect_up, 10) == 0);

    /* Non-touchscreen HID (Eso_Knob) passes straight through untouched. */
    uint8_t knob3[] = { 0x01, 0x00, 0xff };
    assert(cursor_pinch_intercept_post(&fake_knob_dev, knob3, 3, post) == 0);
    assert(posts == 3 && observed_dev == &fake_knob_dev && observed_len == 3 && memcmp(observed, knob3, 3) == 0);

    /* 3. Two-contact pinch press/move/heartbeat/watchdog/lift with distinct Transducer Indices (0 and 1). */
    uint8_t p[] = { 1,2,3,4,1, 100,0,17,0, 0xab,3,0x37,1 };
    uint8_t expected_pinch[] = { 0xC0,100,0,17,0, 0xC1,0xab,3,0x37,1 };
    command(0, 0, p, sizeof(p), NULL);
    command(0, BUS_FLAG_BINARY, p, sizeof(p) - 1, NULL);
    p[3] = 0; command(0, BUS_FLAG_BINARY, p, sizeof(p), NULL); p[3] = 4;
    p[4] = 2; command(0, BUS_FLAG_BINARY, p, sizeof(p), NULL);
    assert(posts == 3);
    p[4] = 1; command(0, BUS_FLAG_BINARY, p, sizeof(p), NULL);
    assert(held && posts == 4 && observed_dev == &fake_touch_dev && observed_len == 10
           && memcmp(observed, expected_pinch, 10) == 0);

    /* While 2-contact pinch is held, stray 5-byte single-touch report is suppressed. */
    assert(cursor_pinch_intercept_post(&fake_touch_dev, single_down, 5, post) == 0);
    assert(posts == 4);

    p[4] = 3; command(0, BUS_FLAG_BINARY, p, sizeof(p), NULL);
    assert(held && posts == 4);
    p[4] = 2; p[5] = 110; command(0, BUS_FLAG_BINARY, p, sizeof(p), NULL);
    assert(held && posts == 5 && observed[0] == 0xC0 && observed[1] == 110 && observed[5] == 0xC1);

    /* Watchdog timeout lifts pinch cleanly (index 0=0x00, index 1=0x01) and re-enables 5->10 promotion. */
    last_sample = now_ms() - 501;
    cursor_pinch_tick();
    assert(!held && posts == 6 && observed[0] == 0x00 && observed[5] == 0x01);
    assert(cursor_pinch_intercept_post(&fake_touch_dev, single_down, 5, post) == 0);
    assert(posts == 7 && observed_len == 10 && observed[0] == 0xC0 && observed[5] == 0x01);

    /* 4. Session teardown lifts active pinch but keeps Eso_TouchScreen 5->10 promotion active! */
    p[4] = 1; command(0, BUS_FLAG_BINARY, p, sizeof(p), NULL);
    assert(held && posts == 8);
    teardown(&fake_knob_dev, NULL, 0);
    teardown(&fake_session, &p, 0);
    assert(held);
    teardown(&fake_session, NULL, 0);
    assert(!held && posts == 9 && observed[0] == 0x00 && observed[5] == 0x01);
    assert(device == &fake_touch_dev && g_upgraded_dev == &fake_touch_dev && owner == NULL);
    assert(cursor_pinch_intercept_post(&fake_touch_dev, single_down, 5, post) == 0);
    assert(posts == 10 && observed_len == 10);

    /* A delayed press cannot pin the touchscreen after a phone switch, even
     * if the bus socket and upgraded device survive the session. */
    command(0, BUS_FLAG_BINARY, p, sizeof(p), NULL);
    assert(posts == 10 && !held);
    assert(last_ready_token == 0);
    int next_session = 0;
    cursor_pinch_prepare(&next_session);
    assert(owner == &next_session && desc_sets == 1 && last_ready_token == 0x01020305);
    command(0, BUS_FLAG_BINARY, p, sizeof(p), NULL);
    assert(posts == 10 && !held);
    p[3] = 5;
    command(0, BUS_FLAG_BINARY, p, sizeof(p), NULL);
    assert(posts == 11 && held);
    cursor_pinch_prepare(&next_session);
    assert(held && token == 0x01020305);
    cursor_pinch_prepare(&fake_session); /* takeover before old teardown */
    assert(!held && posts == 12 && last_ready_token == 0x01020306);
    teardown(&next_session, NULL, 0);
    command(0, BUS_FLAG_BINARY, p, sizeof(p), NULL);
    assert(!held && posts == 12 && owner == &fake_session && last_ready_token == 0x01020306);

    /* Failed SETUP must not steal ownership or rotate the live owner's token. */
    int bad_session = 0;
    hook_setup_ctx_t bad_ctx;
    memset(&bad_ctx, 0, sizeof(bad_ctx));
    bad_ctx.session = &bad_session;
    bad_ctx.result = -1;
    setup_response(&bad_ctx);
    assert(owner == &fake_session && token == 0x01020306 && last_ready_token == 0x01020306);

    /* Full native bus queue during takeover: ready_dirty retries on tick and delivers token. */
    fail_bus_send = 1;
    int third_session = 0;
    hook_setup_ctx_t ok_ctx;
    memset(&ok_ctx, 0, sizeof(ok_ctx));
    ok_ctx.session = &third_session;
    ok_ctx.result = 0;
    setup_response(&ok_ctx);
    assert(owner == &third_session && token == 0x01020307 && last_ready_token == 0x01020306 && ready_dirty);
    fail_bus_send = 0;
    cursor_pinch_tick();
    assert(!ready_dirty && last_ready_token == 0x01020307);

    /* Late /info (NULL session) after teardown must not resurrect owner or publish nonzero. */
    teardown(&third_session, NULL, 0);
    assert(owner == NULL && last_ready_token == 0);
    cursor_pinch_prepare(NULL);
    assert(owner == NULL && last_ready_token == 0);

    /* 5. Module shutdown clears upgraded hook and releases retained ref. */
    shutdown_module();
    assert(!device && !g_upgraded_dev && retained == released && released == 7 && last_ready_token == 0);
    puts("Pinch HID PASS (129B transducer-indexed Eso_TouchScreen upgrade on /info #1, 5->10 promotion, 2-contact pinch)");
    return 0;
}
