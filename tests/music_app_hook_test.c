/* music_app_hook: the playback app and its kind go to Java; the Music app is only started on
 * Java's command and when the Identification declares it, with the phone's own library. */
#include "media/music_app_hook.h"
#include "media/media_nav_hook.h"
#include "framework/bus.h"
#include "framework/bus_protocol.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static uint8_t g_event[160];
static uint32_t g_event_len;
static int g_events, g_injected;
static uint16_t g_id;
static uint8_t g_out[160];
static size_t g_out_len;
static bus_handler_t g_cmd;

void bus_set_sticky(uint16_t type, bool sticky) { assert(type == EVT_PLAYBACK_APP && sticky); }
hook_result_t bus_on(uint16_t type, bus_handler_t h, void *ctx) {
    (void)ctx; assert(type == CMD_MUSIC_START); g_cmd = h; return HOOK_OK;
}
void bus_off(uint16_t type) { assert(type == CMD_MUSIC_START); g_cmd = NULL; }
hook_result_t bus_send(uint16_t type, uint8_t flags, const uint8_t *p, uint32_t len) {
    assert(type == EVT_PLAYBACK_APP && flags == (BUS_FLAG_BINARY | BUS_FLAG_STICKY) && len <= sizeof(g_event));
    memcpy(g_event, p, len); g_event_len = len; g_events++;
    return HOOK_OK;
}
hook_result_t hook_inject_message(uint16_t id, const uint8_t *p, size_t len) {
    g_id = id; g_out_len = len; g_injected++;
    if (len) memcpy(g_out, p, len);
    return HOOK_OK;
}

static void message(uint16_t id, const uint8_t *payload, size_t len) {
    hook_context_t ctx;
    iap2_frame_t f;
    memset(&ctx, 0, sizeof(ctx)); memset(&f, 0, sizeof(f));
    ctx.direction = MSG_DIR_INCOMING;
    f.msgid = id; f.payload = payload; f.payload_len = len;
    assert(!music_app_module_def.on_message(&ctx, &f));
}

static void app(const char *bundle) {
    uint8_t in[160], out[168];
    size_t n = iap2_build_tlv_str(in, sizeof(in), 16, bundle);
    n = iap2_build_tlv(out, sizeof(out), 1, in, n);
    message(0x5001, out, n);
}

static void expect(int kind, int can, const char *bundle) {
    assert(g_event[0] == kind && g_event[1] == can);
    assert(g_event_len == 2 + strlen(bundle) && !memcmp(g_event + 2, bundle, strlen(bundle)));
}

static size_t library(uint8_t *out, size_t max, const char *uuid, uint8_t type) {
    uint8_t in[160];
    size_t n = iap2_build_tlv_str(in, sizeof(in), 0, "name");
    n += iap2_build_tlv_str(in + n, sizeof(in) - n, 1, uuid);
    n += iap2_build_tlv(in + n, sizeof(in) - n, 2, &type, 1);
    return iap2_build_tlv(out, max, 0, in, n);
}

static void identify(int declares) {
    uint8_t b[] = { 0x40,0x40, 0,14, 0x1d,1, 0,8, 0,6, 0x4c,0, 0x4c,6 };
    if (!declares) b[13] = 2;
    assert(music_app_module_def.on_identify(NULL, b, sizeof(b), sizeof(b)) == sizeof(b));
}

int main(void) {
    static const uint8_t want[] = { 0,8, 0,0, 'M','P','B',0 };
    uint8_t libs[320];
    size_t n;

    assert(media_nav_app_kind("com.apple.music") == MEDIA_APP_AUDIO);
    assert(media_nav_app_kind("com.apple.MobileSMS") == MEDIA_APP_MESSAGES);
    assert(media_nav_app_kind("com.apple.MobileSMS.ext") == MEDIA_APP_MESSAGES);
    assert(media_nav_app_kind("com.apple.MobileSMSx") == MEDIA_APP_OTHER);
    assert(media_nav_app_kind("com.apple.mobilesafari") == MEDIA_APP_OTHER);
    assert(media_nav_app_kind("") == MEDIA_APP_UNKNOWN && media_nav_app_kind(NULL) == MEDIA_APP_UNKNOWN);

    music_app_module_def.on_init();
    expect(MEDIA_APP_UNKNOWN, 0, "");
    app("com.apple.MobileSMS");
    expect(MEDIA_APP_MESSAGES, 0, "com.apple.MobileSMS");
    g_cmd(CMD_MUSIC_START, 0, NULL, 0, NULL);
    assert(g_injected == 0);                            /* not declared: never sent */

    identify(1);
    expect(MEDIA_APP_MESSAGES, 1, "com.apple.MobileSMS");
    n = g_events; app("com.apple.MobileSMS"); app("");
    assert(g_events == (int)n);                         /* no news; empty between tracks */

    /* First use: ask for the libraries, then play the phone's own one, not Radio. */
    g_cmd(CMD_MUSIC_START, 0, NULL, 0, NULL);
    assert(g_injected == 1 && g_id == 0x4c00 && g_out_len == 0);
    n = library(libs, sizeof(libs), "RADIO", 2);
    message(0x4c01, libs, n);
    assert(g_injected == 1);
    n += library(libs + n, sizeof(libs) - n, "MPB", 0);
    message(0x4c01, libs, n);
    assert(g_injected == 2 && g_id == 0x4c06 && g_out_len == sizeof(want) && !memcmp(g_out, want, sizeof(want)));
    message(0x4c01, libs, n);
    assert(g_injected == 2);                            /* once per command */
    g_cmd(CMD_MUSIC_START, 0, NULL, 0, NULL);
    assert(g_injected == 3 && g_id == 0x4c06);          /* known by now */
    message(0x4c01, libs, 7);                           /* cut short */
    app("com.apple.Music");
    expect(MEDIA_APP_AUDIO, 1, "com.apple.Music");

    identify(1);                                        /* new link: ask again */
    g_cmd(CMD_MUSIC_START, 0, NULL, 0, NULL);
    assert(g_injected == 4 && g_id == 0x4c00);
    music_app_module_def.on_state(NULL, HOOK_EVENT_DISCONNECT, NULL);
    expect(MEDIA_APP_UNKNOWN, 0, "");
    message(0x4c01, libs, n);
    assert(g_injected == 4);
    music_app_module_def.on_shutdown();
    assert(!g_cmd);
    puts("PASS");
    return 0;
}
