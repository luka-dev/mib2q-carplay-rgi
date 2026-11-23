/* Host unit test for hook/touch_cursor/cursor_overlay.c (Siri fluid bloom + SDF) under ASan/UBSan. */
#define CURSOR_OVERLAY_TESTING 1
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../hook/framework/bus.h"
#include "../hook/framework/bus_protocol.h"

/* Minimal bus stubs for host test */
static bus_handler_t g_cmd_handler;
static void *g_cmd_ctx;
static uint8_t g_ready_sent = 0xFF;
static int g_ready_count;

void bus_set_sticky(uint16_t type, bool sticky) { (void)type; (void)sticky; }
hook_result_t bus_on(uint16_t type, bus_handler_t handler, void *ctx) {
    if (type == CMD_CURSOR_STATE) { g_cmd_handler = handler; g_cmd_ctx = ctx; }
    return HOOK_OK;
}
void bus_off(uint16_t type) {
    if (type == CMD_CURSOR_STATE) { g_cmd_handler = NULL; g_cmd_ctx = NULL; }
}
hook_result_t bus_send(uint16_t type, uint8_t flags, const uint8_t *payload, uint32_t len) {
    (void)flags;
    if (type == EVT_CURSOR_READY && payload && len == 1) {
        g_ready_sent = payload[0];
        g_ready_count++;
    }
    return HOOK_OK;
}

#include "../hook/touch_cursor/cursor_overlay.c"

static struct {
    uint8_t pixels[CURSOR_CANVAS_W * CURSOR_CANVAS_H * 4];
    int pos[2];
    int visible;
    int alpha;
    int zorder;
    int post_count;
    int flush_count;
    int pos_count;
    int destroyed;
} mock;

static int m_create_ctx(screen_context_t *c, int t) { (void)t; *c = (screen_context_t)0x1111; return 0; }
static int m_destroy_ctx(screen_context_t c) { (void)c; mock.destroyed++; return 0; }
static int m_get_ctx_iv(screen_context_t c, int p, int *v) {
    (void)c; if (p == SCREEN_PROPERTY_DISPLAY_COUNT) { *v = 2; return 0; } return -1;
}
static int m_get_ctx_pv(screen_context_t c, int p, void **v) {
    (void)c; if (p == SCREEN_PROPERTY_DISPLAYS) { v[0] = (void*)0xD1; v[1] = (void*)0xD4; return 0; } return -1;
}
static int m_get_disp_iv(screen_display_t d, int p, int *v) {
    if (p == SCREEN_PROPERTY_ID) { *v = (d == (void*)0xD4) ? 4 : 1; return 0; } return -1;
}
static int m_create_win(screen_window_t *w, screen_context_t c) { (void)c; *w = (screen_window_t)0x2222; return 0; }
static int m_destroy_win(screen_window_t w) { (void)w; mock.destroyed++; return 0; }
static int m_set_win_iv(screen_window_t w, int p, const int *v) {
    (void)w;
    if (p == SCREEN_PROPERTY_POSITION) { mock.pos[0] = v[0]; mock.pos[1] = v[1]; mock.pos_count++; }
    else if (p == SCREEN_PROPERTY_VISIBLE) mock.visible = v[0];
    else if (p == SCREEN_PROPERTY_GLOBAL_ALPHA) mock.alpha = v[0];
    else if (p == SCREEN_PROPERTY_ZORDER) mock.zorder = v[0];
    return 0;
}
static int m_set_win_pv(screen_window_t w, int p, void **v) { (void)w; (void)p; (void)v; return 0; }
static int m_get_win_pv(screen_window_t w, int p, void **v) {
    (void)w; if (p == SCREEN_PROPERTY_RENDER_BUFFERS) { v[0] = (void*)0xB0; v[1] = (void*)0xB1; return 0; } return -1;
}
static int m_create_bufs(screen_window_t w, int n) { (void)w; (void)n; return 0; }
static int m_get_buf_pv(screen_buffer_t b, int p, void **v) {
    (void)b; if (p == SCREEN_PROPERTY_POINTER) { *v = mock.pixels; return 0; } return -1;
}
static int m_get_buf_iv(screen_buffer_t b, int p, int *v) {
    (void)b; if (p == SCREEN_PROPERTY_STRIDE) { *v = CURSOR_CANVAS_W * 4; return 0; } return -1;
}
static int m_post_win(screen_window_t w, screen_buffer_t b, int c, const int *r, int f) {
    (void)w; (void)b; (void)c; (void)r; (void)f;
    mock.post_count++;
    return 0;
}
static int m_flush_ctx(screen_context_t c, int f) { (void)c; (void)f; mock.flush_count++; return 0; }

static void send_cmd(uint8_t flags, uint16_t x, uint16_t y, uint8_t alpha, uint16_t mw, uint16_t mh) {
    uint8_t p[10];
    p[0] = flags;
    p[1] = (uint8_t)(x & 0xFF); p[2] = (uint8_t)(x >> 8);
    p[3] = (uint8_t)(y & 0xFF); p[4] = (uint8_t)(y >> 8);
    p[5] = alpha;
    p[6] = (uint8_t)(mw & 0xFF); p[7] = (uint8_t)(mw >> 8);
    p[8] = (uint8_t)(mh & 0xFF); p[9] = (uint8_t)(mh >> 8);
    g_cmd_handler(CMD_CURSOR_STATE, BUS_FLAG_BINARY, p, sizeof(p), g_cmd_ctx);
}

static void wait_flush(int target_flushes) {
    for (int i = 0; i < 200 && mock.flush_count < target_flushes; i++) usleep(2000);
}

static uint32_t px_at(const uint8_t *buf, int x, int y) {
    return ((const uint32_t *)buf)[y * CURSOR_CANVAS_W + x];
}

static void assert_premul(const uint8_t *img) {
    for (int i = 0; i < CURSOR_CANVAS_W * CURSOR_CANVAS_H; i++) {
        uint32_t v = ((const uint32_t *)img)[i];
        uint8_t r = (uint8_t)(v & 0xFFu);
        uint8_t g = (uint8_t)((v >> 8) & 0xFFu);
        uint8_t b = (uint8_t)((v >> 16) & 0xFFu);
        uint8_t a = (uint8_t)(v >> 24);
        assert(r <= a && g <= a && b <= a);
    }
}

int main(void) {
    uint8_t *img = (uint8_t *)calloc(CURSOR_CANVAS_W * CURSOR_CANVAS_H, 4);
    assert(img != NULL);

    /* 1. Stationary hollow white ring SDF checks + premul invariant. */
    cursor_state_t st = { CURSOR_FLAG_VISIBLE, 512, 240, 255, 0, 0 };
    cursor_overlay_render_rgba(img, CURSOR_CANVAS_W * 4, CURSOR_CANVAS_W, CURSOR_CANVAS_H, &st);
    assert(px_at(img, 0, 0) == 0u);
    /* Hollow center (zero UI occlusion!) */
    assert((px_at(img, CURSOR_CANVAS_W / 2, CURSOR_CANVAS_H / 2) >> 24) == 0u);
    /* Crisp white ring at r = 20 */
    uint32_t r_px = px_at(img, CURSOR_CANVAS_W / 2 + 20, CURSOR_CANVAS_H / 2);
    assert((r_px >> 24) > 200u);
    assert((r_px & 0xFFu) > 190u && ((r_px >> 8) & 0xFFu) > 190u && ((r_px >> 16) & 0xFFu) > 190u);
    assert_premul(img);

    /* 2. Wake/Press multi-wave circular Siri burst around hollow ring. */
    cursor_anim_t burst_anim = { 0.0f, 1.0f, 0.0f, 1.4f, 0.95f, 0.0f, -1.0f, 0.0f, 0, 1 };
    cursor_overlay_render_rgba_anim(img, CURSOR_CANVAS_W * 4, CURSOR_CANVAS_W, CURSOR_CANVAS_H, &st, &burst_anim);
    assert_premul(img);
    int burst_px = 0;
    for (int dx = -42; dx <= 42; dx++) {
        for (int dy = -42; dy <= 42; dy++) {
            int r2 = dx * dx + dy * dy;
            if (r2 < 10 * 10 || r2 > 40 * 40) continue;
            uint32_t v = px_at(img, CURSOR_CANVAS_W / 2 + dx, CURSOR_CANVAS_H / 2 + dy);
            uint8_t r = (uint8_t)(v & 0xFFu), g = (uint8_t)((v >> 8) & 0xFFu), b = (uint8_t)((v >> 16) & 0xFFu);
            uint8_t a = (uint8_t)(v >> 24);
            if (a > 50 && (abs((int)r - (int)g) > 20 || abs((int)g - (int)b) > 20)) burst_px++;
        }
    }
    assert(burst_px > 500);

    /* 3. Steady glide right: 1 clean chromatic wave on leading (+X) arc, calm back (-X) arc! */
    cursor_anim_t glide_anim = { 0.95f, 1.0f, 0.0f, 1.2f, 0.0f, 0.0f, -1.0f, 0.0f, 0, 1 };
    cursor_overlay_render_rgba_anim(img, CURSOR_CANVAS_W * 4, CURSOR_CANVAS_W, CURSOR_CANVAS_H, &st, &glide_anim);
    assert_premul(img);
    int lead_px = 0, trail_px = 0;
    for (int dx = 16; dx <= 40; dx++) {
        for (int dy = -20; dy <= 20; dy++) {
            uint32_t v = px_at(img, CURSOR_CANVAS_W / 2 + dx, CURSOR_CANVAS_H / 2 + dy);
            uint8_t r = (uint8_t)(v & 0xFFu), g = (uint8_t)((v >> 8) & 0xFFu), b = (uint8_t)((v >> 16) & 0xFFu);
            if ((v >> 24) > 60 && (abs((int)r - (int)g) > 25 || abs((int)g - (int)b) > 25)) lead_px++;
        }
    }
    for (int dx = -40; dx <= -16; dx++) {
        for (int dy = -20; dy <= 20; dy++) {
            uint32_t v = px_at(img, CURSOR_CANVAS_W / 2 + dx, CURSOR_CANVAS_H / 2 + dy);
            uint8_t r = (uint8_t)(v & 0xFFu), g = (uint8_t)((v >> 8) & 0xFFu), b = (uint8_t)((v >> 16) & 0xFFu);
            if ((v >> 24) > 60 && (abs((int)r - (int)g) > 25 || abs((int)g - (int)b) > 25)) trail_px++;
        }
    }
    assert(lead_px > 180 && trail_px == 0);

    /* 4. Vector turn handoff: 2nd wave blooms in new color while previous wave fades! */
    cursor_anim_t turn_anim = { 0.85f, 0.0f, 1.0f, 2.0f, 0.0f, 0.75f, 1.0f, 0.0f, 1, 0 };
    cursor_overlay_render_rgba_anim(img, CURSOR_CANVAS_W * 4, CURSOR_CANVAS_W, CURSOR_CANVAS_H, &st, &turn_anim);
    assert_premul(img);
    int bottom_blue = 0;
    for (int dx = -18; dx <= 18; dx++) {
        for (int dy = 18; dy <= 40; dy++) {
            uint32_t v = px_at(img, CURSOR_CANVAS_W / 2 + dx, CURSOR_CANVAS_H / 2 + dy);
            uint8_t r = (uint8_t)(v & 0xFFu), b = (uint8_t)((v >> 16) & 0xFFu);
            if ((v >> 24) > 60 && (int)b > (int)r + 40) bottom_blue++;
        }
    }
    assert(bottom_blue > 120);

    /* 3. Morphed rounded-rect check. */
    cursor_state_t morph = { CURSOR_FLAG_VISIBLE | CURSOR_FLAG_MORPHED, 512, 240, 255, 90, 56 };
    cursor_overlay_render_rgba(img, CURSOR_CANVAS_W * 4, CURSOR_CANVAS_W, CURSOR_CANVAS_H, &morph);
    assert_premul(img);
    assert((px_at(img, CURSOR_CANVAS_W / 2 + 44, CURSOR_CANVAS_H / 2) >> 24) > 180u);
    assert(px_at(img, CURSOR_CANVAS_W / 2 + 65, CURSOR_CANVAS_H / 2) == 0u);
    free(img);

    /* 4. Full threaded lifecycle: stationary show, animated move bloom -> spring settle,
     *    press morph, hide, and watchdog. */
    memset(&mock, 0, sizeof(mock));
    g_scr.create_context          = m_create_ctx;
    g_scr.destroy_context         = m_destroy_ctx;
    g_scr.get_context_property_iv = m_get_ctx_iv;
    g_scr.get_context_property_pv = m_get_ctx_pv;
    g_scr.get_display_property_iv = m_get_disp_iv;
    g_scr.create_window           = m_create_win;
    g_scr.destroy_window          = m_destroy_win;
    g_scr.set_window_property_iv  = m_set_win_iv;
    g_scr.set_window_property_pv  = m_set_win_pv;
    g_scr.get_window_property_pv  = m_get_win_pv;
    g_scr.create_window_buffers   = m_create_bufs;
    g_scr.get_buffer_property_pv  = m_get_buf_pv;
    g_scr.get_buffer_property_iv  = m_get_buf_iv;
    g_scr.post_window             = m_post_win;
    g_scr.flush_context           = m_flush_ctx;

    cursor_overlay_module.on_init();
    assert(g_ready_sent == 1 && g_ready_count == 1);
    assert(mock.zorder == CURSOR_ZORDER && mock.visible == 0);

    int f0 = mock.flush_count;
    send_cmd(CURSOR_FLAG_VISIBLE, 300, 200, 255, 0, 0);
    wait_flush(f0 + 1);
    assert(mock.visible == 1 && mock.post_count >= 1);

    /* Fast swipe triggers Siri bloom redraws + settles cleanly on timer. */
    int p_before = mock.post_count;
    send_cmd(CURSOR_FLAG_VISIBLE, 460, 220, 255, 0, 0);
    usleep(80000);
    assert(mock.post_count > p_before);
    assert(mock.pos[0] == 460 - CURSOR_CANVAS_W / 2 && mock.pos[1] == 220 - CURSOR_CANVAS_H / 2);

    /* Shape change (pressed + morphed) posts immediately. */
    int f2 = mock.flush_count;
    send_cmd(CURSOR_FLAG_VISIBLE | CURSOR_FLAG_PRESSED | CURSOR_FLAG_MORPHED, 460, 220, 255, 62, 62);
    wait_flush(f2 + 1);
    assert(mock.visible == 1);

    /* Hide immediately. */
    int f3 = mock.flush_count;
    send_cmd(0, 460, 220, 0, 0, 0);
    wait_flush(f3 + 1);
    assert(mock.visible == 0);

    /* Watchdog timeout auto-hides stuck cursor. */
    int f4 = mock.flush_count;
    send_cmd(CURSOR_FLAG_VISIBLE, 100, 100, 255, 0, 0);
    wait_flush(f4 + 1);
    assert(mock.visible == 1);
    pthread_mutex_lock(&g_lock);
    g_last_cmd_ms -= (CURSOR_WATCHDOG_MS + 500u);
    pthread_mutex_unlock(&g_lock);
    int f5 = mock.flush_count;
    cursor_overlay_tick();
    wait_flush(f5 + 1);
    assert(mock.visible == 0);

    cursor_overlay_module.on_shutdown();
    assert(mock.destroyed == 2);
    printf("Cursor Overlay PASS (Siri chromatic fluid bloom, spring settle, SDF circle/morph, premul RGBA, hide, watchdog)\n");
    return 0;
}
