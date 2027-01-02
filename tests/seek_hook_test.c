/* seek_hook: readiness needs both 0x5003 in the Identification and the app's
 * SetElapsedTimeAvailable; a position goes out as 0x5003 parameter 0 only then. */
#include "media/seek_hook.h"
#include "framework/bus.h"
#include "framework/bus_protocol.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static uint8_t g_ready[16];
static int g_ready_n, g_injected;
static uint8_t g_out[8];
static bus_handler_t g_cmd;

void bus_set_sticky(uint16_t type, bool sticky) { assert(type == EVT_SEEK_READY && sticky); }
hook_result_t bus_on(uint16_t type, bus_handler_t h, void *ctx) {
    (void)ctx; assert(type == CMD_SEEK_TO); g_cmd = h; return HOOK_OK;
}
void bus_off(uint16_t type) { assert(type == CMD_SEEK_TO); g_cmd = NULL; }
hook_result_t bus_send(uint16_t type, uint8_t flags, const uint8_t *p, uint32_t len) {
    assert(type == EVT_SEEK_READY && flags == (BUS_FLAG_BINARY | BUS_FLAG_STICKY) && len == 1);
    g_ready[g_ready_n++] = *p;
    return HOOK_OK;
}
hook_result_t hook_inject_message(uint16_t id, const uint8_t *p, size_t len) {
    assert(id == 0x5003 && len == sizeof(g_out));
    memcpy(g_out, p, len);
    g_injected++;
    return HOOK_OK;
}

static void identify(int declares) {
    uint8_t b[] = { 0x40,0x40, 0,14, 0x1d,1, 0,8, 0,6, 0x50,0, 0x50,3 };
    if (!declares) b[13] = 2;
    assert(seek_module_def.on_identify(NULL, b, sizeof(b), sizeof(b)) == sizeof(b));
}

static void playback(const uint8_t *payload, size_t len) {
    hook_context_t ctx;
    iap2_frame_t f;
    memset(&ctx, 0, sizeof(ctx)); memset(&f, 0, sizeof(f));
    ctx.direction = MSG_DIR_INCOMING;
    f.msgid = 0x5001; f.payload = payload; f.payload_len = len;
    assert(!seek_module_def.on_message(&ctx, &f));
}

static void seek_to(void) {
    static const uint8_t ms[4] = { 0, 4, 0x6c, 0xd0 };
    g_cmd(CMD_SEEK_TO, 0, ms, sizeof(ms), NULL);
    g_cmd(CMD_SEEK_TO, 0, ms, 3, NULL);
}

int main(void) {
    static const uint8_t yes[] = { 0,9, 0,1, 0,5, 0,13, 1 }, no[] = { 0,9, 0,1, 0,5, 0,13, 0 };
    static const uint8_t elapsed[] = { 0,12, 0,1, 0,8, 0,1, 0,0,1,0 };
    static const uint8_t broken[] = { 0,9, 0,1, 0,9, 0,13, 1 };
    static const uint8_t want[8] = { 0,8, 0,0, 0,4, 0x6c,0xd0 };

    seek_module_def.on_init();
    assert(g_ready_n == 1 && g_ready[0] == 0);
    playback(yes, sizeof(yes)); seek_to();
    assert(g_ready_n == 1 && g_injected == 0);          /* wired: not declared */
    identify(1);
    assert(g_ready_n == 2 && g_ready[1] == 1);
    playback(elapsed, sizeof(elapsed)); playback(broken, sizeof(broken));
    assert(g_ready_n == 2);
    seek_to();
    assert(g_injected == 1 && !memcmp(g_out, want, sizeof(want)));
    playback(no, sizeof(no)); seek_to();
    assert(g_ready_n == 3 && g_ready[2] == 0 && g_injected == 1);
    playback(yes, sizeof(yes));
    identify(0);
    assert(g_ready_n == 5 && g_ready[4] == 0);
    identify(1);
    seek_module_def.on_state(NULL, HOOK_EVENT_DISCONNECT, NULL);
    assert(g_ready_n == 7 && g_ready[6] == 0);
    seek_module_def.on_shutdown();
    assert(!g_cmd);
    puts("PASS");
    return 0;
}
