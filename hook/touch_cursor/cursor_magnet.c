/*
 * Tier 2 CV UI-element magnetism detector for CarPlay Main Screen (1024x480).
 *
 * When the cursor is visible, periodically (~5 Hz) captures Display 4 downscaled
 * to 256x120 RGBA8888 via QNX Screen's hardware C2D scaler (screen_read_display),
 * runs a fast (<1 ms on ARMv7, zero heap alloc) multi-threshold 4-connected
 * RGB-gradient component extractor to locate high-contrast CarPlay icons, pills,
 * and buttons, and publishes compact EVT_CURSOR_TARGETS frames over CarplayBus.
 *
 * Tier 1 (exact iOS 26.6.2 Dock coordinates) always lives in PadGestures.java
 * at 0 ms; if screen_read_display is unavailable/unprivileged on a given target,
 * this module degrades cleanly to no-op with 0% CPU.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
#include "cursor_magnet.h"
#include "../framework/bus.h"
#include "../framework/bus_protocol.h"
#include "../framework/logging.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifdef __QNX__
#include <screen/screen.h>
#else
typedef void *screen_context_t;
typedef void *screen_display_t;
typedef void *screen_pixmap_t;
typedef void *screen_buffer_t;
#define SCREEN_APPLICATION_CONTEXT      0
#define SCREEN_FORMAT_RGBA8888          8
#define SCREEN_USAGE_READ               (1 << 1)
#define SCREEN_USAGE_WRITE              (1 << 2)
#define SCREEN_PROPERTY_BUFFER_SIZE     5
#define SCREEN_PROPERTY_FORMAT          14
#define SCREEN_PROPERTY_POINTER         34
#define SCREEN_PROPERTY_RENDER_BUFFERS  37
#define SCREEN_PROPERTY_STRIDE          44
#define SCREEN_PROPERTY_USAGE           48
#define SCREEN_PROPERTY_DISPLAY_COUNT   59
#define SCREEN_PROPERTY_DISPLAYS        60
#define SCREEN_PROPERTY_ID              87
#endif

DEFINE_LOG_MODULE(CURSOR_MAG);

#define MAGNET_DISPLAY_ID   4
#define MAGNET_INTERVAL_MS  200u
#define MAGNET_DOCK_LEFT_X  26     /* 104 px on 1024x480 — owned by Tier 1 */
#define MAGNET_DOCK_RIGHT_X (CURSOR_MAGNET_W - 26)
#define MAX_CANDS           64

typedef struct {
    int cx, cy, hw, hh, area;
} cand_t;

static inline int iabs_diff(int a, int b) {
    int d = a - b;
    return d < 0 ? -d : d;
}

/* Pure C multi-threshold 4-connected RGB-gradient detector (zero malloc). */
int cursor_magnet_detect_rgba256x120(const uint8_t *rgba, int stride_bytes,
                                     cursor_target_t *out, int max_targets) {
    if (!rgba || stride_bytes < CURSOR_MAGNET_W * 4 || !out || max_targets <= 0)
        return 0;
    if (max_targets > CURSOR_MAGNET_MAX_TARGETS)
        max_targets = CURSOR_MAGNET_MAX_TARGETS;

    const int W = CURSOR_MAGNET_W;
    const int H = CURSOR_MAGNET_H;

    /* Scratch buffers (~90 KB total; allocated once or static? Keep static under
     * single worker thread — safe and avoids blowing QNX's small thread stacks). */
    static uint16_t mag[CURSOR_MAGNET_H][CURSOR_MAGNET_W];
    static uint8_t  vis[CURSOR_MAGNET_H][CURSOR_MAGNET_W];
    static uint16_t stack_r[CURSOR_MAGNET_H * CURSOR_MAGNET_W];
    static uint16_t stack_c[CURSOR_MAGNET_H * CURSOR_MAGNET_W];

    memset(mag, 0, sizeof(mag));

    /* Max-channel RGB gradient (catches vivid icons on dark/blue wallpapers). */
    for (int r = 1; r < H - 1; r++) {
        const uint8_t *row_u = rgba + (size_t)(r - 1) * (size_t)stride_bytes;
        const uint8_t *row_m = rgba + (size_t)r       * (size_t)stride_bytes;
        const uint8_t *row_d = rgba + (size_t)(r + 1) * (size_t)stride_bytes;
        for (int c = MAGNET_DOCK_LEFT_X; c < W - 1; c++) {
            int oL = (c - 1) * 4;
            int oC = c * 4;
            int oR = (c + 1) * 4;
            int gx0 = iabs_diff(row_m[oR + 0], row_m[oL + 0]);
            int gx1 = iabs_diff(row_m[oR + 1], row_m[oL + 1]);
            int gx2 = iabs_diff(row_m[oR + 2], row_m[oL + 2]);
            int gx = gx0 > gx1 ? gx0 : gx1;
            if (gx2 > gx) gx = gx2;

            int gy0 = iabs_diff(row_d[oC + 0], row_u[oC + 0]);
            int gy1 = iabs_diff(row_d[oC + 1], row_u[oC + 1]);
            int gy2 = iabs_diff(row_d[oC + 2], row_u[oC + 2]);
            int gy = gy0 > gy1 ? gy0 : gy1;
            if (gy2 > gy) gy = gy2;

            mag[r][c] = (uint16_t)(gx + gy);
        }
    }

    static const uint16_t thresholds[3] = { 110u, 72u, 44u };
    cand_t cands[MAX_CANDS];
    int n_cands = 0;

    for (int pass = 0; pass < 3; pass++) {
        uint16_t th = thresholds[pass];
        memset(vis, 0, sizeof(vis));
        for (int r = 2; r < H - 2; r++) {
            for (int c = MAGNET_DOCK_LEFT_X; c < W - 2; c++) {
                if (mag[r][c] <= th || vis[r][c]) continue;
                int sp = 0;
                stack_r[sp] = (uint16_t)r;
                stack_c[sp] = (uint16_t)c;
                sp++;
                vis[r][c] = 1;
                int r0 = r, r1 = r, c0 = c, c1 = c, cnt = 0;
                while (sp > 0) {
                    sp--;
                    int cr = stack_r[sp];
                    int cc = stack_c[sp];
                    cnt++;
                    if (cr < r0) r0 = cr;
                    if (cr > r1) r1 = cr;
                    if (cc < c0) c0 = cc;
                    if (cc > c1) c1 = cc;
                    static const int dr[4] = { -1, 1, 0, 0 };
                    static const int dc[4] = { 0, 0, -1, 1 };
                    for (int k = 0; k < 4; k++) {
                        int nr = cr + dr[k];
                        int nc = cc + dc[k];
                        if (nr >= 1 && nr < H - 1 && nc >= MAGNET_DOCK_LEFT_X && nc < W - 1
                                && mag[nr][nc] > th && !vis[nr][nc]) {
                            vis[nr][nc] = 1;
                            stack_r[sp] = (uint16_t)nr;
                            stack_c[sp] = (uint16_t)nc;
                            sp++;
                        }
                    }
                }
                int bw = (c1 - c0 + 1) * 4;
                int bh = (r1 - r0 + 1) * 4;
                if (bw >= 48 && bw <= 380 && bh >= 38 && bh <= 156 && cnt >= 22) {
                    int max_d = bw > bh ? bw : bh;
                    int min_d = bw < bh ? bw : bh;
                    if (max_d <= min_d * 7 && n_cands < MAX_CANDS) {
                        cands[n_cands].cx   = (c0 + c1) * 2 + 2;
                        cands[n_cands].cy   = (r0 + r1) * 2 + 2;
                        cands[n_cands].hw   = bw / 2;
                        cands[n_cands].hh   = bh / 2;
                        cands[n_cands].area = bw * bh;
                        n_cands++;
                    }
                }
            }
        }
    }

    /* Sort largest area first (simple insertion sort, n <= 64). */
    for (int i = 1; i < n_cands; i++) {
        cand_t key = cands[i];
        int j = i - 1;
        while (j >= 0 && cands[j].area < key.area) {
            cands[j + 1] = cands[j];
            j--;
        }
        cands[j + 1] = key;
    }

    /* Suppress overlapping / nested glyph detections. */
    int kept = 0;
    for (int i = 0; i < n_cands && kept < max_targets; i++) {
        bool overlap = false;
        for (int j = 0; j < kept; j++) {
            int dx = iabs_diff(cands[i].cx, out[j].cx);
            int dy = iabs_diff(cands[i].cy, out[j].cy);
            int lim_x = ((cands[i].hw + (int)out[j].hw) * 65) / 100;
            int lim_y = ((cands[i].hh + (int)out[j].hh) * 65) / 100;
            if (dx < lim_x && dy < lim_y) {
                overlap = true;
                break;
            }
        }
        if (!overlap) {
            out[kept].cx = (uint16_t)cands[i].cx;
            out[kept].cy = (uint16_t)cands[i].cy;
            out[kept].hw = (uint16_t)cands[i].hw;
            out[kept].hh = (uint16_t)cands[i].hh;
            kept++;
        }
    }
    return kept;
}

uint32_t cursor_magnet_encode(const cursor_target_t *targets, int count,
                              uint8_t *buf, uint32_t cap) {
    if (!buf || cap < 2u) return 0;
    if (count < 0) count = 0;
    if (count > CURSOR_MAGNET_MAX_TARGETS) count = CURSOR_MAGNET_MAX_TARGETS;
    uint32_t needed = 2u + (uint32_t)count * 8u;
    if (needed > cap) return 0;
    buf[0] = (uint8_t)count;
    buf[1] = 0u;
    for (int i = 0; i < count; i++) {
        uint8_t *p = buf + 2u + (uint32_t)i * 8u;
        p[0] = (uint8_t)(targets[i].cx & 0xFFu); p[1] = (uint8_t)(targets[i].cx >> 8);
        p[2] = (uint8_t)(targets[i].cy & 0xFFu); p[3] = (uint8_t)(targets[i].cy >> 8);
        p[4] = (uint8_t)(targets[i].hw & 0xFFu); p[5] = (uint8_t)(targets[i].hw >> 8);
        p[6] = (uint8_t)(targets[i].hh & 0xFFu); p[7] = (uint8_t)(targets[i].hh >> 8);
    }
    return needed;
}

/* ============================================================
 * Optional QNX Screen C2D readback scanner (active only while cursor visible)
 * ============================================================ */
#ifndef CURSOR_MAGNET_TESTING

typedef struct {
    int (*create_context)(screen_context_t *, int);
    int (*destroy_context)(screen_context_t);
    int (*get_context_property_iv)(screen_context_t, int, int *);
    int (*get_context_property_pv)(screen_context_t, int, void **);
    int (*get_display_property_iv)(screen_display_t, int, int *);
    int (*create_pixmap)(screen_pixmap_t *, screen_context_t);
    int (*destroy_pixmap)(screen_pixmap_t);
    int (*set_pixmap_property_iv)(screen_pixmap_t, int, const int *);
    int (*create_pixmap_buffer)(screen_pixmap_t);
    int (*get_pixmap_property_pv)(screen_pixmap_t, int, void **);
    int (*get_buffer_property_pv)(screen_buffer_t, int, void **);
    int (*get_buffer_property_iv)(screen_buffer_t, int, int *);
    int (*read_display)(screen_display_t, screen_buffer_t, int, const int *, int);
} mag_screen_api_t;

static mag_screen_api_t g_mscr;
static void            *g_mlib = NULL;
static screen_context_t g_mctx = NULL;
static screen_display_t g_mdisp = NULL;
static screen_pixmap_t  g_mpix = NULL;
static screen_buffer_t  g_mbuf = NULL;
static uint8_t         *g_mpixels = NULL;
static int              g_mstride = 0;

static pthread_mutex_t  g_mlock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t   g_mcond = PTHREAD_COND_INITIALIZER;
static pthread_t        g_mtid;
static bool             g_mthread = false;
static bool             g_mstop = false;
static bool             g_mactive = false;

static bool mag_init_screen(void) {
    g_mlib = dlopen("libscreen.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!g_mlib) g_mlib = dlopen("/proc/boot/libscreen.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!g_mlib) return false;
#define MLOAD(field, sym) do {                                   \
        void *s = dlsym(g_mlib, sym);                            \
        if (!s) { dlclose(g_mlib); g_mlib = NULL; return false; }\
        memcpy(&g_mscr.field, &s, sizeof(s));                    \
    } while (0)
    MLOAD(create_context,          "screen_create_context");
    MLOAD(destroy_context,         "screen_destroy_context");
    MLOAD(get_context_property_iv, "screen_get_context_property_iv");
    MLOAD(get_context_property_pv, "screen_get_context_property_pv");
    MLOAD(get_display_property_iv, "screen_get_display_property_iv");
    MLOAD(create_pixmap,           "screen_create_pixmap");
    MLOAD(destroy_pixmap,          "screen_destroy_pixmap");
    MLOAD(set_pixmap_property_iv,  "screen_set_pixmap_property_iv");
    MLOAD(create_pixmap_buffer,    "screen_create_pixmap_buffer");
    MLOAD(get_pixmap_property_pv,  "screen_get_pixmap_property_pv");
    MLOAD(get_buffer_property_pv,  "screen_get_buffer_property_pv");
    MLOAD(get_buffer_property_iv,  "screen_get_buffer_property_iv");
    MLOAD(read_display,            "screen_read_display");
#undef MLOAD

    if (g_mscr.create_context(&g_mctx, SCREEN_APPLICATION_CONTEXT) != 0 || !g_mctx) goto fail;
    int count = 0;
    if (g_mscr.get_context_property_iv(g_mctx, SCREEN_PROPERTY_DISPLAY_COUNT, &count) != 0
            || count <= 0 || count > 8) goto fail;
    screen_display_t displays[8];
    memset(displays, 0, sizeof(displays));
    if (g_mscr.get_context_property_pv(g_mctx, SCREEN_PROPERTY_DISPLAYS, (void **)displays) != 0) goto fail;
    g_mdisp = displays[0];
    for (int i = 0; i < count; i++) {
        int id = -1;
        if (g_mscr.get_display_property_iv(displays[i], SCREEN_PROPERTY_ID, &id) == 0
                && id == MAGNET_DISPLAY_ID) {
            g_mdisp = displays[i];
            break;
        }
    }
    if (g_mscr.create_pixmap(&g_mpix, g_mctx) != 0 || !g_mpix) goto fail;
    int size[2] = { CURSOR_MAGNET_W, CURSOR_MAGNET_H };
    int fmt     = SCREEN_FORMAT_RGBA8888;
    int usage   = SCREEN_USAGE_READ | SCREEN_USAGE_WRITE;
    if (g_mscr.set_pixmap_property_iv(g_mpix, SCREEN_PROPERTY_FORMAT, &fmt) != 0) goto fail;
    if (g_mscr.set_pixmap_property_iv(g_mpix, SCREEN_PROPERTY_USAGE, &usage) != 0) goto fail;
    if (g_mscr.set_pixmap_property_iv(g_mpix, SCREEN_PROPERTY_BUFFER_SIZE, size) != 0) goto fail;
    if (g_mscr.create_pixmap_buffer(g_mpix) != 0) goto fail;
    if (g_mscr.get_pixmap_property_pv(g_mpix, SCREEN_PROPERTY_RENDER_BUFFERS, (void **)&g_mbuf) != 0 || !g_mbuf) goto fail;
    if (g_mscr.get_buffer_property_pv(g_mbuf, SCREEN_PROPERTY_POINTER, (void **)&g_mpixels) != 0 || !g_mpixels) goto fail;
    if (g_mscr.get_buffer_property_iv(g_mbuf, SCREEN_PROPERTY_STRIDE, &g_mstride) != 0 || g_mstride < CURSOR_MAGNET_W * 4) goto fail;

    /* Probe one readback upfront so we immediately disable cleanly if Screen denies it. */
    if (g_mscr.read_display(g_mdisp, g_mbuf, 0, NULL, 0) != 0) {
        LOG_INFO(LOG_MODULE, "screen_read_display unavailable; Tier 1 Dock magnetism only");
        goto fail;
    }
    return true;

fail:
    if (g_mpix) { g_mscr.destroy_pixmap(g_mpix); g_mpix = NULL; }
    if (g_mctx) { g_mscr.destroy_context(g_mctx); g_mctx = NULL; }
    if (g_mlib) { dlclose(g_mlib); g_mlib = NULL; }
    g_mbuf = NULL; g_mpixels = NULL; g_mdisp = NULL;
    return false;
}

static void *magnet_thread(void *arg) {
    (void)arg;
    uint8_t last_wire[2 + CURSOR_MAGNET_MAX_TARGETS * 8];
    uint32_t last_len = 0;

    for (;;) {
        pthread_mutex_lock(&g_mlock);
        while (!g_mstop && !g_mactive) {
            pthread_cond_wait(&g_mcond, &g_mlock);
        }
        if (g_mstop) {
            pthread_mutex_unlock(&g_mlock);
            break;
        }
        pthread_mutex_unlock(&g_mlock);

        if (g_mscr.read_display(g_mdisp, g_mbuf, 0, NULL, 0) == 0) {
            cursor_target_t targets[CURSOR_MAGNET_MAX_TARGETS];
            int n = cursor_magnet_detect_rgba256x120(g_mpixels, g_mstride,
                                                     targets, CURSOR_MAGNET_MAX_TARGETS);
            uint8_t wire[2 + CURSOR_MAGNET_MAX_TARGETS * 8];
            uint32_t len = cursor_magnet_encode(targets, n, wire, sizeof(wire));
            if (len > 0 && (len != last_len || memcmp(wire, last_wire, len) != 0)) {
                memcpy(last_wire, wire, len);
                last_len = len;
                bus_send(EVT_CURSOR_TARGETS, BUS_FLAG_BINARY, wire, len);
            }
        }
        usleep(MAGNET_INTERVAL_MS * 1000u);
    }
    return NULL;
}

void cursor_magnet_set_active(bool visible) {
    pthread_mutex_lock(&g_mlock);
    if (g_mactive != visible) {
        g_mactive = visible;
        if (visible) pthread_cond_signal(&g_mcond);
    }
    pthread_mutex_unlock(&g_mlock);
}

static void magnet_init(void) {
    pthread_mutex_lock(&g_mlock);
    g_mstop = false;
    g_mactive = false;
    if (mag_init_screen()) {
        if (pthread_create(&g_mtid, NULL, magnet_thread, NULL) == 0) {
            g_mthread = true;
            LOG_INFO(LOG_MODULE, "Tier 2 CV magnetism active (256x120 @ 5 Hz when cursor visible)");
        } else {
            g_mscr.destroy_pixmap(g_mpix); g_mpix = NULL;
            g_mscr.destroy_context(g_mctx); g_mctx = NULL;
            dlclose(g_mlib); g_mlib = NULL;
        }
    }
    pthread_mutex_unlock(&g_mlock);
}

static void magnet_shutdown(void) {
    pthread_mutex_lock(&g_mlock);
    bool join = g_mthread;
    g_mstop = true;
    pthread_cond_broadcast(&g_mcond);
    pthread_mutex_unlock(&g_mlock);

    if (join) pthread_join(g_mtid, NULL);

    pthread_mutex_lock(&g_mlock);
    g_mthread = false;
    if (g_mpix) { g_mscr.destroy_pixmap(g_mpix); g_mpix = NULL; }
    if (g_mctx) { g_mscr.destroy_context(g_mctx); g_mctx = NULL; }
    if (g_mlib) { dlclose(g_mlib); g_mlib = NULL; }
    pthread_mutex_unlock(&g_mlock);
}

const hook_module_def_t cursor_magnet_module = {
    .name = "cursor-magnet",
    .priority = HOOK_PRIORITY_LOW,
    .on_init = magnet_init,
    .on_shutdown = magnet_shutdown,
};

#endif /* !CURSOR_MAGNET_TESTING */
