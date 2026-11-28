/* Host unit test for hook/touch_cursor/cursor_overlay.c (Siri fluid bloom + SDF) under ASan/UBSan. */
#define CURSOR_OVERLAY_TESTING 1
#include <assert.h>
#include <errno.h>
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

/* Mock Screen: two full-screen render buffers that swap on every post, plus the
 * DisplayManager managed-window handshake (ID_STRING + manage group + MANAGER_STRING). */
#define SCR_BYTES (CURSOR_SCREEN_W * CURSOR_SCREEN_H * 4)
static struct {
    uint8_t *buf[2];
    int render;                 /* index of the current render buffer */
    uint8_t *front;             /* last posted buffer */
    int dirty[4];
    char id_string[32];
    char group[64];
    int manage_count;
    int win_seq;                /* windows created so far */
    int adopt;                  /* 1: DisplayManager stamps its manager string */
    int invalid;                /* 1: window property reads fail with EBADF */
    int visible;
    int display_set;
    int transparency;
    int alpha_mode_sets;
    int usage;
    int size[2], buffer_size[2];
    int position_sets, zorder_sets;
    int post_count;
    int flush_count;
    int win_destroyed, ctx_destroyed;
} mock;

static int m_create_ctx(screen_context_t *c, int t) { (void)t; *c = (screen_context_t)0x1111; return 0; }
static int m_destroy_ctx(screen_context_t c) { (void)c; mock.ctx_destroyed++; return 0; }
static int m_get_ctx_iv(screen_context_t c, int p, int *v) {
    (void)c; if (p == SCREEN_PROPERTY_DISPLAY_COUNT) { *v = 2; return 0; } return -1;
}
static int m_get_ctx_pv(screen_context_t c, int p, void **v) {
    (void)c; if (p == SCREEN_PROPERTY_DISPLAYS) { v[0] = (void*)0xD1; v[1] = (void*)0xD4; return 0; } return -1;
}
static int m_get_disp_iv(screen_display_t d, int p, int *v) {
    if (p == SCREEN_PROPERTY_ID) { *v = (d == (void*)0xD4) ? 4 : 1; return 0; } return -1;
}
static int m_create_win(screen_window_t *w, screen_context_t c) {
    (void)c;
    mock.win_seq++;
    mock.render = 0;
    mock.front = NULL;
    /* Screen hands out uninitialised buffers: poison them so a missing clear shows. */
    memset(mock.buf[0], 0x5A, SCR_BYTES);
    memset(mock.buf[1], 0xA5, SCR_BYTES);
    *w = (screen_window_t)(uintptr_t)(0x2000 + mock.win_seq);
    return 0;
}
static int m_destroy_win(screen_window_t w) { (void)w; mock.win_destroyed++; return 0; }
static int m_set_win_iv(screen_window_t w, int p, const int *v) {
    (void)w;
    if (p == SCREEN_PROPERTY_POSITION) mock.position_sets++;
    else if (p == SCREEN_PROPERTY_ZORDER) mock.zorder_sets++;
    else if (p == SCREEN_PROPERTY_VISIBLE) mock.visible = v[0];
    else if (p == SCREEN_PROPERTY_TRANSPARENCY) mock.transparency = v[0];
    else if (p == SCREEN_PROPERTY_ALPHA_MODE) mock.alpha_mode_sets++;
    else if (p == SCREEN_PROPERTY_USAGE) mock.usage = v[0];
    else if (p == SCREEN_PROPERTY_SIZE) { mock.size[0] = v[0]; mock.size[1] = v[1]; }
    else if (p == SCREEN_PROPERTY_BUFFER_SIZE) { mock.buffer_size[0] = v[0]; mock.buffer_size[1] = v[1]; }
    return 0;
}
static int m_set_win_pv(screen_window_t w, int p, void **v) {
    (void)w;
    if (p == SCREEN_PROPERTY_DISPLAY && v[0] == (void*)0xD4) mock.display_set = 1;
    return 0;
}
static int m_set_win_cv(screen_window_t w, int p, int len, const char *v) {
    (void)w;
    if (p == SCREEN_PROPERTY_ID_STRING && len < (int)sizeof(mock.id_string)) {
        memcpy(mock.id_string, v, (size_t)len);
        mock.id_string[len] = '\0';
    }
    return 0;
}
static int m_get_win_cv(screen_window_t w, int p, int len, char *v) {
    (void)w;
    if (p != SCREEN_PROPERTY_MANAGER_STRING) return -1;
    if (mock.invalid) { errno = EBADF; return -1; }
    snprintf(v, (size_t)len + 1, "%s", mock.adopt ? CURSOR_MANAGER_STRING : "");
    return 0;
}
static int m_manage_win(screen_window_t w, const char *group) {
    (void)w;
    snprintf(mock.group, sizeof(mock.group), "%s", group);
    mock.manage_count++;
    return 0;
}
static int m_get_win_pv(screen_window_t w, int p, void **v) {
    (void)w;
    if (p == SCREEN_PROPERTY_RENDER_BUFFERS) {
        v[0] = (void*)(uintptr_t)(0xB0 + mock.render);
        v[1] = (void*)(uintptr_t)(0xB0 + (mock.render ^ 1));
        return 0;
    }
    return -1;
}
static int m_create_bufs(screen_window_t w, int n) { (void)w; return n == 2 ? 0 : -1; }
static int m_get_buf_pv(screen_buffer_t b, int p, void **v) {
    if (p == SCREEN_PROPERTY_POINTER) { *v = mock.buf[(uintptr_t)b - 0xB0]; return 0; } return -1;
}
static int m_get_buf_iv(screen_buffer_t b, int p, int *v) {
    (void)b; if (p == SCREEN_PROPERTY_STRIDE) { *v = CURSOR_SCREEN_W * 4; return 0; } return -1;
}
static int m_post_win(screen_window_t w, screen_buffer_t b, int c, const int *r, int f) {
    (void)w; (void)f;
    assert(c == 1);
    assert(r[0] >= 0 && r[1] >= 0 && r[2] <= CURSOR_SCREEN_W && r[3] <= CURSOR_SCREEN_H);
    assert(r[0] < r[2] && r[1] < r[3]);
    assert((uintptr_t)b - 0xB0 == (uintptr_t)mock.render);
    memcpy(mock.dirty, r, sizeof(mock.dirty));
    mock.front = mock.buf[mock.render];
    mock.render ^= 1;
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

static void wait_posts(int target) {
    for (int i = 0; i < 1000 && mock.post_count < target; i++) usleep(2000);
    assert(mock.post_count >= target);
}

static void wait_ready(uint8_t want) {
    for (int i = 0; i < 2500 && g_ready_sent != want; i++) usleep(2000);
    assert(g_ready_sent == want);
}

static uint32_t front_px(int x, int y) {
    return ((const uint32_t *)mock.front)[y * CURSOR_SCREEN_W + x];
}

/* Count non-transparent pixels of the posted frame outside the given rectangle. */
static int front_stray(int x0, int y0, int x1, int y1) {
    int stray = 0;
    const uint32_t *px = (const uint32_t *)mock.front;
    for (int y = 0; y < CURSOR_SCREEN_H; y++) {
        for (int x = 0; x < CURSOR_SCREEN_W; x++) {
            if (px[y * CURSOR_SCREEN_W + x] != 0u && (x < x0 || x >= x1 || y < y0 || y >= y1)) stray++;
        }
    }
    return stray;
}

/* Wait until the animation settled (no posts for 150 ms). */
static void wait_idle(void) {
    int last = -1;
    for (int i = 0; i < 100 && last != mock.post_count; i++) { last = mock.post_count; usleep(150000); }
}

static uint32_t px_at(const uint8_t *buf, int x, int y) {
    return ((const uint32_t *)buf)[y * CURSOR_CANVAS_W + x];
}

static void assert_premul(const uint8_t *img) {
    /* Premultiplied-alpha contract: R,G,B <= A on every pixel (prevents additive white blowout on MDP4). */
    for (int i = 0; i < CURSOR_CANVAS_W * CURSOR_CANVAS_H; i++) {
        uint32_t v = ((const uint32_t *)img)[i];
        uint32_t r = v & 0xFFu, g = (v >> 8) & 0xFFu, b = (v >> 16) & 0xFFu, a = v >> 24;
        assert(r <= a && g <= a && b <= a);
    }
}

int main(void) {
    uint8_t *img = (uint8_t *)calloc(CURSOR_CANVAS_W * CURSOR_CANVAS_H, 4);
    assert(img != NULL);

    /* 1. Stationary dual-tone white ring (R=24) + subtle translucent frosted center + charcoal outer keyline. */
    cursor_state_t st = { CURSOR_FLAG_VISIBLE, 512, 240, 255 };
    cursor_overlay_render_rgba(img, CURSOR_CANVAS_W * 4, CURSOR_CANVAS_W, CURSOR_CANVAS_H, &st);
    assert(px_at(img, 0, 0) == 0u);
    /* Subtle translucent frosted center (easy to spot while staying translucent!) */
    uint32_t c_px = px_at(img, CURSOR_CANVAS_W / 2, CURSOR_CANVAS_H / 2);
    assert((c_px >> 24) > 20u && (c_px >> 24) < 55u);
    assert(abs((int)(c_px & 0xFFu) - (int)((c_px >> 8) & 0xFFu)) <= 2);
    /* Crisp pure white rim at r = 24 */
    uint32_t r_px = px_at(img, CURSOR_CANVAS_W / 2 + 24, CURSOR_CANVAS_H / 2);
    assert((r_px >> 24) > 220u);
    assert((r_px & 0xFFu) > 210u && ((r_px >> 8) & 0xFFu) > 210u && ((r_px >> 16) & 0xFFu) > 210u);
    /* Tight charcoal keyline right outside rim at r = 26 (dark, high-contrast for white Maps) */
    uint32_t k_px = px_at(img, CURSOR_CANVAS_W / 2 + 26, CURSOR_CANVAS_H / 2);
    assert((k_px >> 24) > 80u && (k_px & 0xFFu) < 40u);
    assert_premul(img);

    /* 2. Wake-up Variant 2 glowing plasma strands around ring. */
    cursor_anim_t wake_anim = { 0.0f, 1.0f, 0.0f, 1.4f, 0.95f, 0.0f, -1.0f, 0.0f, 0, 1, 0.0f, 0.0f };
    cursor_overlay_render_rgba_anim(img, CURSOR_CANVAS_W * 4, CURSOR_CANVAS_W, CURSOR_CANVAS_H, &st, &wake_anim);
    assert_premul(img);
    int wake_px = 0;
    for (int dx = -38; dx <= 38; dx++) {
        for (int dy = -38; dy <= 38; dy++) {
            int r2 = dx * dx + dy * dy;
            if (r2 < 14 * 14 || r2 > 36 * 36) continue;
            uint32_t v = px_at(img, CURSOR_CANVAS_W / 2 + dx, CURSOR_CANVAS_H / 2 + dy);
            uint8_t r = (uint8_t)(v & 0xFFu), g = (uint8_t)((v >> 8) & 0xFFu), b = (uint8_t)((v >> 16) & 0xFFu);
            if ((v >> 24) > 40 && (abs((int)r - (int)g) > 18 || abs((int)g - (int)b) > 18)) wake_px++;
        }
    }
    assert(wake_px > 250);

    /* 3. Steady glide right: 1 luminous outward peak on (+X) arc, calm neutral inner glass, calm (-X) arc! */
    cursor_anim_t glide_anim = { 0.95f, 1.0f, 0.0f, 1.2f, 0.0f, 0.0f, -1.0f, 0.0f, 0, 1, 1.0f, 0.0f };
    cursor_overlay_render_rgba_anim(img, CURSOR_CANVAS_W * 4, CURSOR_CANVAS_W, CURSOR_CANVAS_H, &st, &glide_anim);
    assert_premul(img);
    /* Inner aperture keeps calm neutral translucent fill (zero colored Siri spill inside at r = 12!) */
    uint32_t in_px = px_at(img, CURSOR_CANVAS_W / 2 + 12, CURSOR_CANVAS_H / 2);
    assert((in_px >> 24) > 20u && (in_px >> 24) < 55u);
    assert(abs((int)(in_px & 0xFFu) - (int)((in_px >> 8) & 0xFFu)) <= 2);
    int lead_px = 0, trail_px = 0;
    for (int dx = 26; dx <= 48; dx++) {
        for (int dy = -24; dy <= 24; dy++) {
            uint32_t v = px_at(img, CURSOR_CANVAS_W / 2 + dx, CURSOR_CANVAS_H / 2 + dy);
            uint8_t r = (uint8_t)(v & 0xFFu), g = (uint8_t)((v >> 8) & 0xFFu), b = (uint8_t)((v >> 16) & 0xFFu);
            if ((v >> 24) > 50 && (abs((int)r - (int)g) > 25 || abs((int)g - (int)b) > 25)) lead_px++;
        }
    }
    for (int dx = -48; dx <= -26; dx++) {
        for (int dy = -24; dy <= 24; dy++) {
            uint32_t v = px_at(img, CURSOR_CANVAS_W / 2 + dx, CURSOR_CANVAS_H / 2 + dy);
            uint8_t r = (uint8_t)(v & 0xFFu), g = (uint8_t)((v >> 8) & 0xFFu), b = (uint8_t)((v >> 16) & 0xFFu);
            if ((v >> 24) > 50 && (abs((int)r - (int)g) > 25 || abs((int)g - (int)b) > 25)) trail_px++;
        }
    }
    assert(lead_px > 120 && trail_px == 0);

    /* 4. Knob press: tactile ~8% compression + firmer frosted Liquid Glass hold fill (no rainbow). */
    cursor_state_t press_st = { CURSOR_FLAG_VISIBLE | CURSOR_FLAG_PRESSED, 512, 240, 255 };
    cursor_overlay_render_rgba_anim(img, CURSOR_CANVAS_W * 4, CURSOR_CANVAS_W, CURSOR_CANVAS_H, &press_st, &wake_anim);
    assert_premul(img);
    uint32_t hold_c = px_at(img, CURSOR_CANVAS_W / 2, CURSOR_CANVAS_H / 2);
    assert((hold_c >> 24) > 55u && (hold_c >> 24) < 105u && (hold_c >> 24) > (c_px >> 24) + 20u);
    assert(abs((int)(hold_c & 0xFFu) - (int)((hold_c >> 8) & 0xFFu)) <= 2); /* neutral white */

    /* 4b. Animated scale (wake pop-in 0.77x, overshoot 1.04x) & smooth mid-press (press_t=0.5). */
    cursor_anim_t pop_anim = { 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, -1.0f, 0.0f, 0, 1, 0.77f, 0.0f };
    cursor_overlay_render_rgba_anim(img, CURSOR_CANVAS_W * 4, CURSOR_CANVAS_W, CURSOR_CANVAS_H, &st, &pop_anim);
    assert((px_at(img, CURSOR_CANVAS_W / 2 + 18, CURSOR_CANVAS_H / 2) >> 24) > 200u);
    assert((px_at(img, CURSOR_CANVAS_W / 2 + 24, CURSOR_CANVAS_H / 2) >> 24) == 0u);
    cursor_anim_t mid_press = { 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, -1.0f, 0.0f, 0, 1, 1.0f, 0.5f };
    cursor_overlay_render_rgba_anim(img, CURSOR_CANVAS_W * 4, CURSOR_CANVAS_W, CURSOR_CANVAS_H, &press_st, &mid_press);
    uint32_t mid_c = px_at(img, CURSOR_CANVAS_W / 2, CURSOR_CANVAS_H / 2);
    assert((mid_c >> 24) > (c_px >> 24) + 10u && (mid_c >> 24) < (hold_c >> 24) - 10u);
    assert((px_at(img, CURSOR_CANVAS_W / 2 + 23, CURSOR_CANVAS_H / 2) >> 24) > 220u);
    free(img);

    /* 4. Full threaded lifecycle against the DisplayManager managed-window contract. */
    memset(&mock, 0, sizeof(mock));
    mock.buf[0] = (uint8_t *)malloc(SCR_BYTES);
    mock.buf[1] = (uint8_t *)malloc(SCR_BYTES);
    assert(mock.buf[0] && mock.buf[1]);
    g_scr.create_context          = m_create_ctx;
    g_scr.destroy_context         = m_destroy_ctx;
    g_scr.get_context_property_iv = m_get_ctx_iv;
    g_scr.get_context_property_pv = m_get_ctx_pv;
    g_scr.get_display_property_iv = m_get_disp_iv;
    g_scr.create_window           = m_create_win;
    g_scr.destroy_window          = m_destroy_win;
    g_scr.set_window_property_iv  = m_set_win_iv;
    g_scr.set_window_property_pv  = m_set_win_pv;
    g_scr.set_window_property_cv  = m_set_win_cv;
    g_scr.get_window_property_pv  = m_get_win_pv;
    g_scr.get_window_property_cv  = m_get_win_cv;
    g_scr.manage_window           = m_manage_win;
    g_scr.create_window_buffers   = m_create_bufs;
    g_scr.get_buffer_property_pv  = m_get_buf_pv;
    g_scr.get_buffer_property_iv  = m_get_buf_iv;
    g_scr.post_window             = m_post_win;
    g_scr.flush_context           = m_flush_ctx;

    /* 4a. A created-but-unadopted window is NOT a working cursor: ready stays 0
     *     (this is the live MU1316 failure: window "ready", nothing on the MMI). */
    cursor_overlay_module.on_init();
    assert(g_ready_sent == 0 && g_ready_count == 1);
    assert(strcmp(mock.id_string, "97") == 0 && CURSOR_DISPLAYABLE_ID == 97);
    assert(mock.manage_count == 1 && strcmp(mock.group, "How are you gentlemen?") == 0);
    assert(mock.display_set == 1 && mock.visible == 1);
    assert(mock.size[0] == 1024 && mock.size[1] == 480);
    assert(mock.buffer_size[0] == 1024 && mock.buffer_size[1] == 480);
    assert(mock.transparency == SCREEN_TRANSPARENCY_SOURCE_OVER && mock.usage == SCREEN_USAGE_WRITE);
    assert(mock.alpha_mode_sets == 0);
    usleep(350000);
    assert(g_ready_sent == 0 && mock.post_count == 0);
    send_cmd(CURSOR_FLAG_VISIBLE, 300, 200, 255, 0, 0);   /* ignored while not ready */
    usleep(60000);
    assert(mock.post_count == 0);

    /* 4b. DisplayManager adopts the window -> ready=1, one transparent frame,
     *     then VISIBLE=0 so Display 4 popups keep stock 2-layer alpha blending. */
    mock.adopt = 1;
    wait_ready(1);
    wait_posts(1);
    usleep(20000);
    assert(front_stray(0, 0, 0, 0) == 0 && mock.visible == 0);

    /* 4c. Show: the ring is blitted at the commanded screen position and VISIBLE=1. */
    int p0 = mock.post_count;
    send_cmd(CURSOR_FLAG_VISIBLE, 300, 200, 255, 0, 0);
    wait_posts(p0 + 1);
    wait_idle();
    assert(mock.visible == 1);
    assert((front_px(300 + 24, 200) >> 24) > 220u);          /* white rim (R=24) */
    assert((front_px(300, 200) >> 24) > 20u && (front_px(300, 200) >> 24) < 55u); /* translucent centre */
    assert(front_stray(300 - CURSOR_CANVAS_W / 2, 200 - CURSOR_CANVAS_H / 2,
                       300 + CURSOR_CANVAS_W / 2, 200 + CURSOR_CANVAS_H / 2) == 0);

    /* 4d. Move: new position drawn, old position erased in BOTH buffers, and
     *     the dirty rectangle of the first move covers old + new sprite. */
    p0 = mock.post_count;
    send_cmd(CURSOR_FLAG_VISIBLE, 700, 260, 255, 0, 0);
    wait_posts(p0 + 1);
    wait_idle();
    assert(mock.post_count >= p0 + 2);                       /* motion bloom animated */
    assert((front_px(700 + 24, 260) >> 24) > 220u);
    assert(front_stray(700 - CURSOR_CANVAS_W / 2, 260 - CURSOR_CANVAS_H / 2,
                       700 + CURSOR_CANVAS_W / 2, 260 + CURSOR_CANVAS_H / 2) == 0);
    assert(mock.position_sets == 0 && mock.zorder_sets == 0); /* geometry belongs to the DM */

    /* 4e. Screen edge: sprite is clipped, no out-of-bounds write (ASan). */
    p0 = mock.post_count;
    send_cmd(CURSOR_FLAG_VISIBLE, 0, 0, 255, 0, 0);
    wait_posts(p0 + 1);
    wait_idle();
    assert((front_px(24, 0) >> 24) > 150u);
    assert(front_stray(0, 0, CURSOR_CANVAS_W / 2, CURSOR_CANVAS_H / 2) == 0);
    p0 = mock.post_count;
    send_cmd(CURSOR_FLAG_VISIBLE, 1023, 479, 255, 0, 0);
    wait_posts(p0 + 1);
    wait_idle();
    assert(front_stray(1023 - CURSOR_CANVAS_W / 2, 479 - CURSOR_CANVAS_H / 2, 1024, 480) == 0);

    /* 4f. Idle fade: half alpha scales the sprite and gently shrinks R (24 -> ~22.6 px). */
    p0 = mock.post_count;
    send_cmd(CURSOR_FLAG_VISIBLE, 500, 240, 255, 0, 0);
    wait_posts(p0 + 1);
    wait_idle();
    uint32_t full = front_px(500 + 24, 240) >> 24;
    p0 = mock.post_count;
    send_cmd(CURSOR_FLAG_VISIBLE, 500, 240, 128, 0, 0);
    wait_posts(p0 + 1);
    wait_idle();
    uint32_t half = front_px(500 + 23, 240) >> 24;
    assert(full > 220u && half > full / 2u - 12u && half < full / 2u + 12u);

    /* 4g. Shape change (pressed -> released) animates squish & rebound then sleeps at 0% CPU. */
    p0 = mock.post_count;
    send_cmd(CURSOR_FLAG_VISIBLE | CURSOR_FLAG_PRESSED, 500, 240, 255, 0, 0);
    wait_posts(p0 + 2);
    wait_idle();
    assert((front_px(500 + 22, 240) >> 24) > 220u);
    p0 = mock.post_count;
    send_cmd(CURSOR_FLAG_VISIBLE, 500, 240, 255, 0, 0);
    wait_posts(p0 + 2);
    wait_idle();
    assert((front_px(500 + 24, 240) >> 24) > 220u);

    /* 4h. Hide = one transparent frame + VISIBLE=0 (restores stock popup blending). */
    p0 = mock.post_count;
    send_cmd(0, 500, 240, 0, 0, 0);
    wait_posts(p0 + 1);
    usleep(20000);
    assert(front_stray(0, 0, 0, 0) == 0 && mock.visible == 0);
    usleep(60000);
    assert(mock.post_count == p0 + 1);                        /* 0% CPU while hidden */

    /* 4i. Watchdog timeout auto-hides a stuck cursor and sets VISIBLE=0. */
    p0 = mock.post_count;
    send_cmd(CURSOR_FLAG_VISIBLE, 100, 100, 255, 0, 0);
    wait_posts(p0 + 1);
    wait_idle();
    assert(front_stray(0, 0, 0, 0) > 0 && mock.visible == 1);
    pthread_mutex_lock(&g_lock);
    g_last_cmd_ms -= (CURSOR_WATCHDOG_MS + 500u);
    pthread_mutex_unlock(&g_lock);
    p0 = mock.post_count;
    cursor_overlay_tick();
    wait_posts(p0 + 1);
    usleep(20000);
    assert(front_stray(0, 0, 0, 0) == 0 && mock.visible == 0);

    /* 4j. DisplayManager disowns the window: ready drops to 0 (Java falls back to
     *     DPAD), the window is rebuilt and re-registered, re-adoption restores ready. */
    send_cmd(CURSOR_FLAG_VISIBLE, 400, 300, 255, 0, 0);
    wait_idle();
    mock.adopt = 0;
    cursor_overlay_tick();
    wait_ready(0);
    assert(mock.win_seq == 2 && mock.win_destroyed == 1 && mock.manage_count == 2);
    p0 = mock.post_count;
    send_cmd(CURSOR_FLAG_VISIBLE, 400, 300, 255, 0, 0);       /* ignored while not ready */
    usleep(60000);
    assert(mock.post_count == p0);
    mock.adopt = 1;
    wait_ready(1);
    p0 = mock.post_count;
    send_cmd(CURSOR_FLAG_VISIBLE, 400, 300, 255, 0, 0);
    wait_posts(p0 + 1);
    wait_idle();
    assert((front_px(400 + 24, 300) >> 24) > 220u);
    assert(front_stray(400 - CURSOR_CANVAS_W / 2, 300 - CURSOR_CANVAS_H / 2,
                       400 + CURSOR_CANVAS_W / 2, 300 + CURSOR_CANVAS_H / 2) == 0);

    /* 4k. Invalidated window handle is rebuilt as well. */
    mock.invalid = 1;
    cursor_overlay_tick();
    wait_ready(0);
    mock.invalid = 0;
    wait_ready(1);
    assert(mock.win_seq == 3 && mock.win_destroyed == 2);

    cursor_overlay_module.on_shutdown();
    assert(mock.win_destroyed == 3 && mock.ctx_destroyed == 1);
    free(mock.buf[0]);
    free(mock.buf[1]);
    printf("Cursor Overlay PASS (Siri ring render, managed displayable 97 handshake, adoption-gated ready, "
           "full-screen blit/erase/clip, fade, hide, watchdog, disown recovery)\n");
    return 0;
}
