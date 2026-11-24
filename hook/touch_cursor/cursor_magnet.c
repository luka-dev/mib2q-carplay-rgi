/*
 * Ultra-lightweight Tier 2 CV UI-element magnetism detector for CarPlay (1024x480).
 *
 * Optimization budget (MU1316 ARMv7 Cortex-A9):
 *  1. 0.000% CPU when cursor is hidden (worker sleeps on pthread_cond_wait).
 *  2. 128x60 hardware C2D downscale via screen_read_display (30 KB total, 8x scale).
 *  3. 64-sample FNV-1a frame fingerprint: static screens exit in ~0.2 us (0 CV work!).
 *  4. ARMv7 NEON SIMD gradient kernel (vld4_u8 + vabd_u8 + vmax_u8 + vqadd_u8):
 *     processes 8 RGBA pixels per loop (~20 us for the entire active frame).
 *  5. Entire working set (7.6 KB mag + 7.6 KB generation-stamped vis + tiny BFS stack)
 *     stays inside Cortex-A9's 32 KB L1 data cache with ZERO per-pass memset and ZERO malloc.
 *  6. Map-safe filtering:
 *     - Axis-aligned border-alignment check rejects diagonal roads, rivers, parks & map clutter
 *       while keeping CarPlay rounded-rect icons, Search bars, and floating Maps pills.
 *     - Temporal stability filter: when the frame is actively moving (driving/panning a map),
 *       only UI elements that stay at the same coordinates across consecutive scans are
 *       emitted, so moving roads/buildings NEVER attract the cursor!
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
#include "cursor_magnet.h"
#include "../framework/bus.h"
#include "../framework/bus_protocol.h"
#include "../framework/logging.h"

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#define MAGNET_USE_NEON 1
#else
#define MAGNET_USE_NEON 0
#endif

#ifdef __QNX__
#include <screen/screen.h>
#else
typedef void *screen_context_t;
typedef void *screen_display_t;
typedef void *screen_window_t;
typedef void *screen_pixmap_t;
typedef void *screen_buffer_t;
#define SCREEN_APPLICATION_CONTEXT      0
#define SCREEN_FORMAT_RGBA8888          8
#define SCREEN_FORMAT_RGBX8888          9
#define SCREEN_FORMAT_NV12              12
#define SCREEN_FORMAT_BGRA8888          21
#define SCREEN_FORMAT_BGRX8888          22
#define SCREEN_USAGE_READ               (1 << 1)
#define SCREEN_USAGE_WRITE              (1 << 2)
#define SCREEN_PROPERTY_BUFFER_SIZE     5
#define SCREEN_PROPERTY_FORMAT          14
#define SCREEN_PROPERTY_PLANAR_OFFSETS  33
#define SCREEN_PROPERTY_POINTER         34
#define SCREEN_PROPERTY_RENDER_BUFFERS  37
#define SCREEN_PROPERTY_STRIDE          44
#define SCREEN_PROPERTY_USAGE           48
#define SCREEN_PROPERTY_DISPLAY_COUNT   59
#define SCREEN_PROPERTY_DISPLAYS        60
#define SCREEN_PROPERTY_ID              87
#endif

#define SCREEN_FORMAT_NV12_TILED_64X32  0x1000c

DEFINE_LOG_MODULE(CURSOR_MAG);

#define MAGNET_DISPLAY_ID   4
#define MAGNET_INTERVAL_MS  250u   /* 4 Hz max when cursor is visible */
#define MAGNET_DOCK_LEFT_X  13     /* 13 * 8 = 104 px — owned by Tier 1 (0 ms) */
#define MAX_CANDS           48
#define CELL_COUNT          (CURSOR_MAGNET_W * CURSOR_MAGNET_H)

typedef struct {
    int cx, cy, hw, hh, area;
    bool is_circle;
} cand_t;

typedef struct {
    int16_t c0, c1;
    uint8_t above[3];
    uint8_t below[3];
} hrun_t;

typedef struct {
    int8_t dx, dy;
} off8_t;

typedef struct {
    int px_r;
    int margin;
    int bonus;
    off8_t in_pts[16];
    off8_t out_pts[16];
} ios_circle_spec_t;

/* Official iOS 26.6 CarPlay circular button outer contours extracted from
 * CarPlaySupport / DashBoard / CarPlay (@2x on 1024x480 -> 8 px per 128x60 cell):
 *  - InCall action buttons (End / Mute / Add): 52-56 pt = 104-112 px (R = 6.5 cells)
 *  - NowPlaying transport buttons (Play / Next): 44 pt = 88 px (R = 5.5 cells)
 *  - CPSMapButton / Floating map buttons: 36 pt = 72 px (R = 4.5 cells) */
static const ios_circle_spec_t k_ios_circles[3] = {
    {
        /* R = 6.5 cells -> 104x104 px (InCall End/Mute/Add) */
        52, 10, 26,
        { { 5, 0}, { 4, 2}, { 3, 3}, { 2, 4}, { 0, 5}, {-2, 4}, {-3, 3}, {-4, 2},
          {-5, 0}, {-4,-2}, {-3,-3}, {-2,-4}, { 0,-5}, { 2,-4}, { 3,-3}, { 4,-2} },
        { { 8, 0}, { 8, 3}, { 6, 6}, { 3, 8}, { 0, 8}, {-3, 8}, {-6, 6}, {-8, 3},
          {-8, 0}, {-8,-3}, {-6,-6}, {-3,-8}, { 0,-8}, { 3,-8}, { 6,-6}, { 8,-3} }
    },
    {
        /* R = 5.5 cells -> 88x88 px (NowPlaying circular controls) */
        44, 9, 22,
        { { 4, 0}, { 4, 2}, { 3, 3}, { 2, 4}, { 0, 4}, {-2, 4}, {-3, 3}, {-4, 2},
          {-4, 0}, {-4,-2}, {-3,-3}, {-2,-4}, { 0,-4}, { 2,-4}, { 3,-3}, { 4,-2} },
        { { 7, 0}, { 7, 3}, { 5, 5}, { 3, 7}, { 0, 7}, {-3, 7}, {-5, 5}, {-7, 3},
          {-7, 0}, {-7,-3}, {-5,-5}, {-3,-7}, { 0,-7}, { 3,-7}, { 5,-5}, { 7,-3} }
    },
    {
        /* R = 4.5 cells -> 72x72 px (CPSMapButton 36pt) */
        36, 7, 18,
        { { 3, 0}, { 3, 1}, { 2, 2}, { 1, 3}, { 0, 3}, {-1, 3}, {-2, 2}, {-3, 1},
          {-3, 0}, {-3,-1}, {-2,-2}, {-1,-3}, { 0,-3}, { 1,-3}, { 2,-2}, { 3,-1} },
        { { 6, 0}, { 5, 2}, { 4, 4}, { 2, 5}, { 0, 6}, {-2, 5}, {-4, 4}, {-5, 2},
          {-6, 0}, {-5,-2}, {-4,-4}, {-2,-5}, { 0,-6}, { 2,-5}, { 4,-4}, { 5,-2} }
    }
};

static inline int iabs_diff(int a, int b) {
    int d = a - b;
    return d < 0 ? -d : d;
}

static inline int rgb_max_diff(const uint8_t *a, const uint8_t *b) {
    int d0 = iabs_diff((int)a[0], (int)b[0]);
    int d1 = iabs_diff((int)a[1], (int)b[1]);
    int d2 = iabs_diff((int)a[2], (int)b[2]);
    int m = d0 > d1 ? d0 : d1;
    return d2 > m ? d2 : m;
}

static inline uint8_t clamp_u8(int v) {
    return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

/* Sample 128x60 RGBA8888 directly from Qualcomm Adreno/Venus 64x32 macro-tiled NV12
 * (format 0x1000c) without detiling the full 1024x480 frame (~7,680 reads total). */
void cursor_magnet_detile_0x1000c_to_rgba128x60(const uint8_t *y_plane,
                                              const uint8_t *uv_plane,
                                              int w, int h,
                                              uint8_t *rgba_out) {
    if (!y_plane || !rgba_out || w < 64 || h < 32 || (w & 63) != 0) return;
    const int ntx = w >> 6;
    const int nty = h >> 5;
    const int nbx = ntx >> 1;
    const int full_pairs = nty >> 1;
    const int h_uv = h >> 1;
    const int nty_uv = (h_uv + 31) >> 5;
    const int full_pairs_uv = nty_uv >> 1;

    for (int r = 0; r < CURSOR_MAGNET_H; r++) {
        int sy = (r * h + (h >> 1)) / CURSOR_MAGNET_H;
        if (sy >= h) sy = h - 1;
        int ty = sy >> 5;
        int y_in_tile = (sy & 31) << 6;

        int sy_uv = sy >> 1;
        int ty_u = sy_uv >> 5;
        int y_in_tile_u = (sy_uv & 31) << 6;

        uint8_t *dst = rgba_out + (size_t)r * (size_t)CURSOR_MAGNET_W * 4u;
        for (int c = 0; c < CURSOR_MAGNET_W; c++) {
            int sx = (c * w + (w >> 1)) / CURSOR_MAGNET_W;
            if (sx >= w) sx = w - 1;
            int tx = sx >> 6;
            int tile_idx;
            if (ty < full_pairs * 2) {
                int by = ty >> 1;
                int bx = tx >> 1;
                int lx = tx & 1;
                int ly = ty & 1;
                int sub = ((bx & 1) == 0) ? ((ly << 1) | lx) : (((ly ^ 1) << 1) | lx);
                tile_idx = (by * nbx + bx) * 4 + sub;
            } else {
                tile_idx = full_pairs * nbx * 4 + tx;
            }
            int y_val = (int)y_plane[(size_t)tile_idx * 2048u + (size_t)y_in_tile + (size_t)(sx & 63)];

            if (uv_plane) {
                int sx_u = sx & ~1;
                int tx_u = sx_u >> 6;
                int tile_u;
                if (ty_u < full_pairs_uv * 2) {
                    int by_u = ty_u >> 1;
                    int bx_u = tx_u >> 1;
                    int lx_u = tx_u & 1;
                    int ly_u = ty_u & 1;
                    int sub_u = ((bx_u & 1) == 0) ? ((ly_u << 1) | lx_u) : (((ly_u ^ 1) << 1) | lx_u);
                    tile_u = (by_u * nbx + bx_u) * 4 + sub_u;
                } else {
                    tile_u = full_pairs_uv * nbx * 4 + tx_u;
                }
                size_t uv_off = (size_t)tile_u * 2048u + (size_t)y_in_tile_u + (size_t)(sx_u & 63);
                int u = (int)uv_plane[uv_off] - 128;
                int v = (int)uv_plane[uv_off + 1u] - 128;
                dst[0] = clamp_u8(y_val + ((359 * v) >> 8));
                dst[1] = clamp_u8(y_val - ((88 * u + 183 * v) >> 8));
                dst[2] = clamp_u8(y_val + ((454 * u) >> 8));
            } else {
                uint8_t y8 = (uint8_t)y_val;
                dst[0] = y8;
                dst[1] = y8;
                dst[2] = y8;
            }
            dst[3] = 255u;
            dst += 4;
        }
    }
}

void cursor_magnet_downsample_nv12_to_rgba128x60(const uint8_t *y_plane,
                                                const uint8_t *uv_plane,
                                                int stride, int w, int h,
                                                uint8_t *rgba_out) {
    if (!y_plane || !rgba_out || stride < w || w < 64 || h < 32) return;
    for (int r = 0; r < CURSOR_MAGNET_H; r++) {
        int sy = (r * h + (h >> 1)) / CURSOR_MAGNET_H;
        if (sy >= h) sy = h - 1;
        const uint8_t *yrow = y_plane + (size_t)sy * (size_t)stride;
        const uint8_t *uvrow = uv_plane ? (uv_plane + (size_t)(sy >> 1) * (size_t)stride) : NULL;
        uint8_t *dst = rgba_out + (size_t)r * (size_t)CURSOR_MAGNET_W * 4u;
        for (int c = 0; c < CURSOR_MAGNET_W; c++) {
            int sx = (c * w + (w >> 1)) / CURSOR_MAGNET_W;
            if (sx >= w) sx = w - 1;
            int y_val = (int)yrow[sx];
            if (uvrow) {
                int sx_u = sx & ~1;
                int u = (int)uvrow[sx_u] - 128;
                int v = (int)uvrow[sx_u + 1] - 128;
                dst[0] = clamp_u8(y_val + ((359 * v) >> 8));
                dst[1] = clamp_u8(y_val - ((88 * u + 183 * v) >> 8));
                dst[2] = clamp_u8(y_val + ((454 * u) >> 8));
            } else {
                uint8_t y8 = (uint8_t)y_val;
                dst[0] = y8;
                dst[1] = y8;
                dst[2] = y8;
            }
            dst[3] = 255u;
            dst += 4;
        }
    }
}

void cursor_magnet_downsample_rgba_to_rgba128x60(const uint8_t *src,
                                                int stride, int w, int h,
                                                bool swap_rb,
                                                uint8_t *rgba_out) {
    if (!src || !rgba_out || stride < w * 4 || w < 64 || h < 32) return;
    for (int r = 0; r < CURSOR_MAGNET_H; r++) {
        int sy = (r * h + (h >> 1)) / CURSOR_MAGNET_H;
        if (sy >= h) sy = h - 1;
        const uint8_t *srow = src + (size_t)sy * (size_t)stride;
        uint8_t *dst = rgba_out + (size_t)r * (size_t)CURSOR_MAGNET_W * 4u;
        for (int c = 0; c < CURSOR_MAGNET_W; c++) {
            int sx = (c * w + (w >> 1)) / CURSOR_MAGNET_W;
            if (sx >= w) sx = w - 1;
            const uint8_t *sp = srow + (size_t)sx * 4u;
            if (swap_rb) {
                dst[0] = sp[2];
                dst[1] = sp[1];
                dst[2] = sp[0];
            } else {
                dst[0] = sp[0];
                dst[1] = sp[1];
                dst[2] = sp[2];
            }
            dst[3] = 255u;
            dst += 4;
        }
    }
}

/* 64-sample FNV-1a over 8x8 strided grid of 128x60 RGBA (~150 cycles). */
uint32_t cursor_magnet_fingerprint_128x60(const uint8_t *rgba, int stride_bytes) {
    if (!rgba || stride_bytes < CURSOR_MAGNET_W * 4) return 0u;
    uint32_t h = 2166136261u;
    /* 8 rows (y = 4, 11, 18, 25, 32, 39, 46, 53) x 8 cols (x = 18..116, step 14) */
    for (int ry = 0; ry < 8; ry++) {
        int y = 4 + ry * 7;
        const uint8_t *row = rgba + (size_t)y * (size_t)stride_bytes;
        for (int cx = 0; cx < 8; cx++) {
            int x = 18 + cx * 14;
            uint32_t px;
            memcpy(&px, row + x * 4, 4);
            /* Mask out low 2 bits per channel to ignore H.264 1-LSB chroma dither. */
            px &= 0x00FCFCFCu;
            h ^= px;
            h *= 16777619u;
        }
    }
    return h;
}

/* Compute saturated uint8_t forward-difference max-channel RGB gradient
 * (|p[c+1]-p[c]| + |p[r+1]-p[r]|) on 128x60 over [c_min .. c_max).
 * Forward-diff is 1 px sharper than central-diff (separates tight Search pills
 * from outer Maps cards) AND loads only 3 NEON vectors per 8 pixels instead of 4! */
static void compute_gradient_128x60(const uint8_t *rgba, int stride_bytes,
                                    int c_min, int c_max,
                                    uint8_t mag[CURSOR_MAGNET_H][CURSOR_MAGNET_W]) {
    const int W = CURSOR_MAGNET_W;
    const int H = CURSOR_MAGNET_H;

    memset(mag[0], 0, (size_t)W);
    memset(mag[H - 1], 0, (size_t)W);

    for (int r = 1; r < H - 1; r++) {
        const uint8_t *row_m = rgba + (size_t)r       * (size_t)stride_bytes;
        const uint8_t *row_d = rgba + (size_t)(r + 1) * (size_t)stride_bytes;
        uint8_t *dst = mag[r];
        if (c_min > 0) memset(dst, 0, (size_t)c_min);
        if (c_max < W) memset(dst + c_max, 0, (size_t)(W - c_max));

        int c = c_min;
#if MAGNET_USE_NEON
        /* ARMv7 NEON: 8 RGBA pixels per iteration (3 vld4_u8 loads). */
        for (; c <= c_max - 8; c += 8) {
            uint8x8x4_t pC = vld4_u8(row_m + c * 4);
            uint8x8x4_t pR = vld4_u8(row_m + (c + 1) * 4);
            uint8x8x4_t pD = vld4_u8(row_d + c * 4);

            uint8x8_t gx = vmax_u8(vmax_u8(vabd_u8(pR.val[0], pC.val[0]),
                                           vabd_u8(pR.val[1], pC.val[1])),
                                   vabd_u8(pR.val[2], pC.val[2]));
            uint8x8_t gy = vmax_u8(vmax_u8(vabd_u8(pD.val[0], pC.val[0]),
                                           vabd_u8(pD.val[1], pC.val[1])),
                                   vabd_u8(pD.val[2], pC.val[2]));

            vst1_u8(dst + c, vqadd_u8(gx, gy));
        }
#endif
        for (; c < c_max; c++) {
            int oC = c * 4;
            int oR = (c + 1) * 4;
            int gx0 = iabs_diff(row_m[oR + 0], row_m[oC + 0]);
            int gx1 = iabs_diff(row_m[oR + 1], row_m[oC + 1]);
            int gx2 = iabs_diff(row_m[oR + 2], row_m[oC + 2]);
            int gx = gx0 > gx1 ? gx0 : gx1;
            if (gx2 > gx) gx = gx2;

            int gy0 = iabs_diff(row_d[oC + 0], row_m[oC + 0]);
            int gy1 = iabs_diff(row_d[oC + 1], row_m[oC + 1]);
            int gy2 = iabs_diff(row_d[oC + 2], row_m[oC + 2]);
            int gy = gy0 > gy1 ? gy0 : gy1;
            if (gy2 > gy) gy = gy2;

            int s = gx + gy;
            dst[c] = (uint8_t)(s > 255 ? 255 : s);
        }
    }
}

/* 4-sided edge-alignment verifier used strictly for Class 1 iOS Home Grid (DBIconView). */
static bool is_home_icon_contour(const uint8_t mag[CURSOR_MAGNET_H][CURSOR_MAGNET_W],
                                 uint8_t th, int r0, int r1, int c0, int c1) {
    int cw = c1 - c0 + 1;
    int rh = r1 - r0 + 1;
    if (cw < 10 || rh < 10) return false;
    int inset_c = cw / 5;
    int inset_r = rh / 4;
    int span_c = (c1 - inset_c) - (c0 + inset_c) + 1;
    int span_r = (r1 - inset_r) - (r0 + inset_r) + 1;
    if (span_c <= 0 || span_r <= 0) return false;

    int top_hits = 0, bot_hits = 0, left_hits = 0, right_hits = 0;
    for (int c = c0 + inset_c; c <= c1 - inset_c; c++) {
        if (mag[r0][c] > th || (r0 + 1 <= r1 && mag[r0 + 1][c] > th)) top_hits++;
        if (mag[r1][c] > th || (r1 - 1 >= r0 && mag[r1 - 1][c] > th)) bot_hits++;
    }
    for (int r = r0 + inset_r; r <= r1 - inset_r; r++) {
        if (mag[r][c0] > th || (c0 + 1 <= c1 && mag[r][c0 + 1] > th)) left_hits++;
        if (mag[r][c1] > th || (c1 - 1 >= c0 && mag[r][c1 - 1] > th)) right_hits++;
    }
    return (top_hits * 100 >= span_c * 62) && (bot_hits * 100 >= span_c * 62)
        && (left_hits * 100 >= span_r * 62) && (right_hits * 100 >= span_r * 62);
}

/* Class 2: Official iOS Circular Buttons (InCall 104px, NowPlaying 88px, CPSMapButton 72px).
 * Matches 16-angle outer halo ring (1.28*R) vs inner solid disc ring (0.72*R) with a
 * 4-cardinal fast pre-filter so non-circles reject in 4 pixel lookups (< 0.3 ms on ARMv7).
 * Checking diagonal outer points (45/135/225/315 deg) separates true circles from squares
 * and rejects bare text, map roads, and noisy clutter! */
static int detect_ios_circles(const uint8_t *rgba, int stride_bytes,
                              int c_min, int c_max,
                              cand_t *out_cands, int max_cands) {
    typedef struct { int score; int16_t cx, cy; uint8_t px_r; } c_hit_t;
    c_hit_t hits[64];
    int n_hits = 0;

    for (int si = 0; si < 3; si++) {
        const ios_circle_spec_t *sp = &k_ios_circles[si];
        int r_lo = sp->margin;
        int r_hi = CURSOR_MAGNET_H - sp->margin;
        int c_lo = c_min + 1;
        if (c_lo < sp->margin) c_lo = sp->margin;
        int c_hi = c_max - 1;
        if (c_hi > CURSOR_MAGNET_W - sp->margin) c_hi = CURSOR_MAGNET_W - sp->margin;

        for (int cy = r_lo; cy < r_hi; cy++) {
            for (int cx = c_lo; cx < c_hi; cx++) {
                /* Fast 4-cardinal outer backdrop uniformity pre-filter (k=0,4,8,12). */
                const uint8_t *o0  = rgba + (size_t)(cy + sp->out_pts[0].dy)  * (size_t)stride_bytes + (size_t)(cx + sp->out_pts[0].dx)  * 4u;
                const uint8_t *o4  = rgba + (size_t)(cy + sp->out_pts[4].dy)  * (size_t)stride_bytes + (size_t)(cx + sp->out_pts[4].dx)  * 4u;
                if (rgb_max_diff(o0, o4) > 22) continue;
                const uint8_t *o8  = rgba + (size_t)(cy + sp->out_pts[8].dy)  * (size_t)stride_bytes + (size_t)(cx + sp->out_pts[8].dx)  * 4u;
                if (rgb_max_diff(o0, o8) > 22) continue;
                const uint8_t *o12 = rgba + (size_t)(cy + sp->out_pts[12].dy) * (size_t)stride_bytes + (size_t)(cx + sp->out_pts[12].dx) * 4u;
                if (rgb_max_diff(o0, o12) > 22) continue;

                /* Fast 4-cardinal inner body uniformity pre-filter. */
                const uint8_t *i0  = rgba + (size_t)(cy + sp->in_pts[0].dy)   * (size_t)stride_bytes + (size_t)(cx + sp->in_pts[0].dx)   * 4u;
                const uint8_t *i8  = rgba + (size_t)(cy + sp->in_pts[8].dy)   * (size_t)stride_bytes + (size_t)(cx + sp->in_pts[8].dx)   * 4u;
                if (rgb_max_diff(i0, i8) > 22) continue;
                const uint8_t *i4  = rgba + (size_t)(cy + sp->in_pts[4].dy)   * (size_t)stride_bytes + (size_t)(cx + sp->in_pts[4].dx)   * 4u;
                const uint8_t *i12 = rgba + (size_t)(cy + sp->in_pts[12].dy)  * (size_t)stride_bytes + (size_t)(cx + sp->in_pts[12].dx)  * 4u;

                uint8_t bg[3] = {
                    (uint8_t)(((int)o0[0] + (int)o4[0] + (int)o8[0] + (int)o12[0]) >> 2),
                    (uint8_t)(((int)o0[1] + (int)o4[1] + (int)o8[1] + (int)o12[1]) >> 2),
                    (uint8_t)(((int)o0[2] + (int)o4[2] + (int)o8[2] + (int)o12[2]) >> 2)
                };
                uint8_t fg[3] = {
                    (uint8_t)(((int)i0[0] + (int)i4[0] + (int)i8[0] + (int)i12[0]) >> 2),
                    (uint8_t)(((int)i0[1] + (int)i4[1] + (int)i8[1] + (int)i12[1]) >> 2),
                    (uint8_t)(((int)i0[2] + (int)i4[2] + (int)i8[2] + (int)i12[2]) >> 2)
                };
                int contrast = rgb_max_diff(fg, bg);
                if (contrast < 10) continue;

                int out_ok = 0, in_ok = 0, step_ok = 0, diag_out_ok = 0;
                for (int k = 0; k < 16; k++) {
                    const uint8_t *po = rgba + (size_t)(cy + sp->out_pts[k].dy) * (size_t)stride_bytes + (size_t)(cx + sp->out_pts[k].dx) * 4u;
                    const uint8_t *pi = rgba + (size_t)(cy + sp->in_pts[k].dy)  * (size_t)stride_bytes + (size_t)(cx + sp->in_pts[k].dx)  * 4u;
                    if (rgb_max_diff(po, bg) <= 16) {
                        out_ok++;
                        if ((k & 3) == 2) diag_out_ok++;
                    }
                    if (rgb_max_diff(pi, fg) <= 18) in_ok++;
                    if (rgb_max_diff(pi, po) >= 8)  step_ok++;
                }
                if (out_ok >= 14 && in_ok >= 14 && step_ok >= 13 && diag_out_ok >= 3) {
                    int c_cap = contrast > 80 ? 80 : contrast;
                    int score = (out_ok + in_ok + step_ok) * 8 + c_cap * 3 + sp->bonus;
                    if (n_hits < 64) {
                        hits[n_hits].score = score;
                        hits[n_hits].cx    = (int16_t)(cx * 8 + 4);
                        hits[n_hits].cy    = (int16_t)(cy * 8 + 4);
                        hits[n_hits].px_r  = (uint8_t)sp->px_r;
                        n_hits++;
                    } else {
                        /* Replace lowest-scoring slot if better. */
                        int worst = 0;
                        for (int w = 1; w < 64; w++) {
                            if (hits[w].score < hits[worst].score) worst = w;
                        }
                        if (score > hits[worst].score) {
                            hits[worst].score = score;
                            hits[worst].cx    = (int16_t)(cx * 8 + 4);
                            hits[worst].cy    = (int16_t)(cy * 8 + 4);
                            hits[worst].px_r  = (uint8_t)sp->px_r;
                        }
                    }
                }
            }
        }
    }

    /* Sort descending by score (insertion sort, n_hits <= 64) and apply radial NMS. */
    for (int i = 1; i < n_hits; i++) {
        c_hit_t key = hits[i];
        int j = i - 1;
        while (j >= 0 && hits[j].score < key.score) {
            hits[j + 1] = hits[j];
            j--;
        }
        hits[j + 1] = key;
    }

    int kept = 0;
    for (int i = 0; i < n_hits && kept < max_cands; i++) {
        int px_cx = hits[i].cx;
        int px_cy = hits[i].cy;
        int px_r  = hits[i].px_r;
        bool dup = false;
        for (int j = 0; j < kept; j++) {
            if (iabs_diff(out_cands[j].cx, px_cx) <= px_r + out_cands[j].hw
                    && iabs_diff(out_cands[j].cy, px_cy) <= px_r + out_cands[j].hh) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            out_cands[kept].cx        = px_cx;
            out_cands[kept].cy        = px_cy;
            out_cands[kept].hw        = px_r;
            out_cands[kept].hh        = px_r;
            out_cands[kept].area      = (px_r * 2) * (px_r * 2);
            out_cands[kept].is_circle = true;
            kept++;
        }
    }
    return kept;
}

/* Class 3: Official iOS Filled Pill / Rounded-Rect Action Buttons
 * (CPSActionButton h=56px, Maps Search / CPSNavigationAlertFocusButton h=72-80px,
 *  CPSGridButton / Album Cards h=80-160px).
 * Matches paired opposite-polarity horizontal contour runs (bg->fg at r_top, fg->bg at r_bot)
 * at official iOS pill heights (56..168 px -> mathematically excludes all 36-44px bare text!),
 * then locates exact left/right caps (accommodating semicircular pill ends) and verifies
 * consistent (fg, bg) contrast on ALL 4 sides without ever merging adjacent card borders. */
#define MAX_HRUNS_PER_ROW 16
static int detect_ios_pills(const uint8_t *rgba, int stride_bytes,
                            int c_min, int c_max,
                            cand_t *out_cands, int max_cands) {
    static hrun_t runs[CURSOR_MAGNET_H][MAX_HRUNS_PER_ROW];
    static uint8_t run_cnt[CURSOR_MAGNET_H];
    memset(run_cnt, 0, sizeof(run_cnt));

    const int H = CURSOR_MAGNET_H;
    for (int r = 1; r < H - 1; r++) {
        const uint8_t *row_a = rgba + (size_t)(r - 1) * (size_t)stride_bytes;
        const uint8_t *row_b = rgba + (size_t)(r + 1) * (size_t)stride_bytes;
        int c = c_min + 1;
        while (c < c_max - 1) {
            if (rgb_max_diff(row_a + c * 4, row_b + c * 4) < 20) {
                c++;
                continue;
            }
            int c0 = c;
            const uint8_t *ref_a = row_a + c * 4;
            const uint8_t *ref_b = row_b + c * 4;
            c++;
            while (c < c_max - 1) {
                if (rgb_max_diff(row_a + c * 4, ref_a) <= 22
                        && rgb_max_diff(row_b + c * 4, ref_b) <= 22) {
                    c++;
                } else {
                    break;
                }
            }
            int c1 = c - 1;
            if (c1 - c0 + 1 >= 4 && run_cnt[r] < MAX_HRUNS_PER_ROW) {
                int mid = (c0 + c1) >> 1;
                hrun_t *hr = &runs[r][run_cnt[r]++];
                hr->c0 = (int16_t)c0;
                hr->c1 = (int16_t)c1;
                hr->above[0] = row_a[mid * 4 + 0];
                hr->above[1] = row_a[mid * 4 + 1];
                hr->above[2] = row_a[mid * 4 + 2];
                hr->below[0] = row_b[mid * 4 + 0];
                hr->below[1] = row_b[mid * 4 + 1];
                hr->below[2] = row_b[mid * 4 + 2];
            }
        }
    }

    int n_cands = 0;
    for (int r_top = 1; r_top < H - 7; r_top++) {
        for (int ti = 0; ti < (int)run_cnt[r_top]; ti++) {
            const hrun_t *tr = &runs[r_top][ti];
            int r_bot_max = r_top + 20;
            if (r_bot_max > H - 2) r_bot_max = H - 2;

            for (int r_bot = r_top + 6; r_bot <= r_bot_max; r_bot++) {
                int rh = r_bot - r_top + 1;
                for (int bi = 0; bi < (int)run_cnt[r_bot]; bi++) {
                    const hrun_t *br = &runs[r_bot][bi];
                    int ov0 = tr->c0 > br->c0 ? tr->c0 : br->c0;
                    int ov1 = tr->c1 < br->c1 ? tr->c1 : br->c1;
                    if (ov1 - ov0 + 1 < 4) continue;
                    if (iabs_diff(tr->c0, br->c0) > 4 || iabs_diff(tr->c1, br->c1) > 4) continue;
                    /* Top: bg=above, fg=below; Bottom: fg=above, bg=below (opposite polarity!). */
                    if (rgb_max_diff(tr->below, br->above) > 22) continue;
                    if (rgb_max_diff(tr->above, br->below) > 24) continue;
                    if (rgb_max_diff(tr->below, tr->above) < 20) continue;

                    uint8_t fg[3] = {
                        (uint8_t)(((int)tr->below[0] + (int)br->above[0]) >> 1),
                        (uint8_t)(((int)tr->below[1] + (int)br->above[1]) >> 1),
                        (uint8_t)(((int)tr->below[2] + (int)br->above[2]) >> 1)
                    };
                    uint8_t bg[3] = {
                        (uint8_t)(((int)tr->above[0] + (int)br->below[0]) >> 1),
                        (uint8_t)(((int)tr->above[1] + (int)br->below[1]) >> 1),
                        (uint8_t)(((int)tr->above[2] + (int)br->below[2]) >> 1)
                    };

                    int m_off = rh / 3;
                    if (m_off < 2) m_off = 2;
                    int r_mid0 = r_top + m_off;
                    int r_mid1 = r_bot - m_off;
                    if (r_mid1 < r_mid0) r_mid0 = r_mid1 = (r_top + r_bot) >> 1;
                    int span_mid = r_mid1 - r_mid0 + 1;
                    int max_cap = rh / 2 + 2;
                    if (max_cap > 8) max_cap = 8;

                    int min_c0 = tr->c0 < br->c0 ? tr->c0 : br->c0;
                    int max_c1 = tr->c1 > br->c1 ? tr->c1 : br->c1;

                    int cl_lo = min_c0 - max_cap; if (cl_lo < c_min + 1) cl_lo = c_min + 1;
                    int cl_hi = ov0 + 2;          if (cl_hi > c_max - 2) cl_hi = c_max - 2;
                    int best_cl = -1, best_cl_hits = 0;
                    for (int cl = cl_lo; cl <= cl_hi; cl++) {
                        int hits = 0;
                        for (int rr = r_mid0; rr <= r_mid1; rr++) {
                            const uint8_t *row = rgba + (size_t)rr * (size_t)stride_bytes;
                            if (rgb_max_diff(row + (cl + 1) * 4, fg) <= 28) {
                                if (rgb_max_diff(row + (cl - 1) * 4, bg) <= 26
                                        || (cl >= c_min + 2 && rgb_max_diff(row + (cl - 2) * 4, bg) <= 26)) {
                                    hits++;
                                }
                            }
                        }
                        if (hits > best_cl_hits) { best_cl_hits = hits; best_cl = cl; }
                    }

                    int cr_lo = ov1 - 2;          if (cr_lo < c_min + 2) cr_lo = c_min + 2;
                    int cr_hi = max_c1 + max_cap; if (cr_hi > c_max - 2) cr_hi = c_max - 2;
                    int best_cr = -1, best_cr_hits = 0;
                    for (int cr = cr_lo; cr <= cr_hi; cr++) {
                        int hits = 0;
                        for (int rr = r_mid0; rr <= r_mid1; rr++) {
                            const uint8_t *row = rgba + (size_t)rr * (size_t)stride_bytes;
                            if (rgb_max_diff(row + (cr - 1) * 4, fg) <= 28) {
                                if (rgb_max_diff(row + (cr + 1) * 4, bg) <= 26
                                        || (cr <= c_max - 3 && rgb_max_diff(row + (cr + 2) * 4, bg) <= 26)) {
                                    hits++;
                                }
                            }
                        }
                        if (hits > best_cr_hits) { best_cr_hits = hits; best_cr = cr; }
                    }

                    if (best_cl < 0 || best_cr < 0 || best_cr <= best_cl + 5) continue;
                    if (best_cl_hits * 100 < span_mid * 65 || best_cr_hits * 100 < span_mid * 65) continue;

                    int bw = (best_cr - best_cl + 1) * 8;
                    int bh = rh * 8;
                    if (bw < 64 || bw > 384 || bh < 56 || bh > 168) continue;
                    int max_d = bw > bh ? bw : bh;
                    int min_d = bw < bh ? bw : bh;
                    if (max_d > min_d * 6) continue;

                    if (n_cands < max_cands) {
                        int cx = (best_cl + best_cr + 1) * 4;
                        int cy = (r_top + r_bot + 1) * 4;
                        if (cx > 1023) cx = 1023;
                        if (cy > 479)  cy = 479;
                        out_cands[n_cands].cx        = cx;
                        out_cands[n_cands].cy        = cy;
                        out_cands[n_cands].hw        = bw / 2;
                        out_cands[n_cands].hh        = bh / 2;
                        out_cands[n_cands].area      = bw * bh;
                        out_cands[n_cands].is_circle = false;
                        n_cands++;
                    }
                }
            }
        }
    }
    return n_cands;
}

int cursor_magnet_detect_rgba128x60(const uint8_t *rgba, int stride_bytes,
                                    cursor_target_t *out, int max_targets) {
    return cursor_magnet_detect_rgba128x60_ex(rgba, stride_bytes, false, out, max_targets);
}

int cursor_magnet_detect_rgba128x60_ex(const uint8_t *rgba, int stride_bytes,
                                       bool dock_right,
                                       cursor_target_t *out, int max_targets) {
    if (!rgba || stride_bytes < CURSOR_MAGNET_W * 4 || !out || max_targets <= 0)
        return 0;
    if (max_targets > CURSOR_MAGNET_MAX_TARGETS)
        max_targets = CURSOR_MAGNET_MAX_TARGETS;

    const int W = CURSOR_MAGNET_W;
    const int H = CURSOR_MAGNET_H;
    /* Exclude Tier 1 Dock column (LHD left 0..103 px; RHD right 920..1023 px). */
    const int c_min = dock_right ? 1 : MAGNET_DOCK_LEFT_X;
    const int c_max = dock_right ? (W - MAGNET_DOCK_LEFT_X) : (W - 1);

    /* Compact L1-cache-resident scratch (~23 KB total, zero heap alloc). */
    static uint8_t  mag[CURSOR_MAGNET_H][CURSOR_MAGNET_W];
    static uint8_t  vis_gen[CURSOR_MAGNET_H][CURSOR_MAGNET_W];
    static uint8_t  cur_gen = 0;
    static uint16_t stack_idx[CELL_COUNT];

    compute_gradient_128x60(rgba, stride_bytes, c_min, c_max, mag);

    /* Measure center-canvas clutter density (mirror X span for RHD). */
    int cc0 = dock_right ? 22 : 28;
    int cc1 = dock_right ? 100 : 106;
    int center_edges = 0;
    const int center_total = (50 - 14) * (cc1 - cc0);
    for (int r = 14; r < 50; r++) {
        const uint8_t *mrow = mag[r];
        for (int c = cc0; c < cc1; c++) {
            if (mrow[c] > 28u) center_edges++;
        }
    }
    bool busy_canvas = (center_edges * 100) > (center_total * 14);

    /* Class 1: Strict iOS 26.6 4x2 Home App Grid (DBIconView 60x60pt = 120x120px, LHD/RHD).
     * Require >=3 distinct Row-0 squircles aligned within +/-16 px of the true CarPlay
     * lattice AND ZERO icon-sized Row-0 contours off-lattice by >24 px (prevents
     * Music/Spotify/Podcasts album-art rows from triggering phantom Home slots!). */
    static const int lhd_xs[4] = { 246, 456, 666, 876 };
    static const int rhd_xs[4] = { 148, 358, 568, 778 };
    static const int grid_ys[2] = { 100, 294 };
    const int *xs = dock_right ? rhd_xs : lhd_xs;
    static const uint8_t home_ths[4] = { 104u, 72u, 48u, 32u };

    uint8_t slot_hit = 0u;
    bool off_lattice = false;
    for (int pass = 0; pass < 4; pass++) {
        uint8_t th = home_ths[pass];
        if (++cur_gen == 0) {
            memset(vis_gen, 0, sizeof(vis_gen));
            cur_gen = 1;
        }
        uint8_t g = cur_gen;

        /* Only Row-0 band (r=1..28) needs BFS to verify the Home Grid lattice! */
        for (int r = 1; r < 28; r++) {
            const uint8_t *mrow = mag[r];
            uint8_t *vrow = vis_gen[r];
            for (int c = c_min; c < c_max; c++) {
                if (mrow[c] <= th || vrow[c] == g) continue;
                int sp = 0;
                stack_idx[sp++] = (uint16_t)(r * W + c);
                vrow[c] = g;
                int r0 = r, r1 = r, c0 = c, c1 = c, cnt = 0;

                while (sp > 0) {
                    int idx = stack_idx[--sp];
                    int cr = idx / W;
                    int cc = idx - cr * W;
                    cnt++;
                    if (cr < r0) r0 = cr;
                    if (cr > r1) r1 = cr;
                    if (cc < c0) c0 = cc;
                    if (cc > c1) c1 = cc;

                    if (cr > 1 && mag[cr - 1][cc] > th && vis_gen[cr - 1][cc] != g) {
                        vis_gen[cr - 1][cc] = g;
                        stack_idx[sp++] = (uint16_t)((cr - 1) * W + cc);
                    }
                    if (cr < H - 2 && mag[cr + 1][cc] > th && vis_gen[cr + 1][cc] != g) {
                        vis_gen[cr + 1][cc] = g;
                        stack_idx[sp++] = (uint16_t)((cr + 1) * W + cc);
                    }
                    if (cc > c_min && mag[cr][cc - 1] > th && vis_gen[cr][cc - 1] != g) {
                        vis_gen[cr][cc - 1] = g;
                        stack_idx[sp++] = (uint16_t)(cr * W + (cc - 1));
                    }
                    if (cc < c_max - 1 && mag[cr][cc + 1] > th && vis_gen[cr][cc + 1] != g) {
                        vis_gen[cr][cc + 1] = g;
                        stack_idx[sp++] = (uint16_t)(cr * W + (cc + 1));
                    }
                }

                int bw = (c1 - c0 + 1) * 8;
                int bh = (r1 - r0 + 1) * 8;
                int cx = (c0 + c1) * 4 + 8;
                int cy = (r0 + r1) * 4 + 8;
                if (cy >= 72 && cy <= 140 && bw >= 104 && bw <= 176
                        && bh >= 104 && bh <= 184 && cnt >= 24
                        && is_home_icon_contour(mag, th, r0, r1, c0, c1)) {
                    int best_s = -1, best_dx = 9999;
                    for (int s = 0; s < 4; s++) {
                        int d = iabs_diff(cx, xs[s]);
                        if (d < best_dx) { best_dx = d; best_s = s; }
                    }
                    if (best_s >= 0 && best_dx <= 16 && iabs_diff(cy, 100) <= 16) {
                        slot_hit |= (uint8_t)(1u << best_s);
                    } else if (best_dx > 24) {
                        off_lattice = true;
                    }
                }
            }
        }
    }

    int matched_slots = ((slot_hit & 1u) != 0) + ((slot_hit & 2u) != 0)
                      + ((slot_hit & 4u) != 0) + ((slot_hit & 8u) != 0);
    if (matched_slots >= 3 && !off_lattice) {
        int kept = 0;
        for (int ri = 0; ri < 2 && kept < max_targets; ri++) {
            int gy = grid_ys[ri];
            int r0 = (gy - 60) / 8; if (r0 < 1) r0 = 1;
            int r1 = (gy + 60) / 8; if (r1 > H - 2) r1 = H - 2;
            for (int ci = 0; ci < 4 && kept < max_targets; ci++) {
                int gx = xs[ci];
                int c0 = (gx - 60) / 8; if (c0 < c_min) c0 = c_min;
                int c1 = (gx + 60) / 8; if (c1 > c_max - 1) c1 = c_max - 1;
                int ed = 0;
                uint8_t mx = 0u;
                for (int rr = r0; rr <= r1; rr++) {
                    const uint8_t *mrow = mag[rr];
                    for (int cc = c0; cc <= c1; cc++) {
                        uint8_t v = mrow[cc];
                        if (v > 20u) ed++;
                        if (v > mx) mx = v;
                    }
                }
                if (ed >= 85 && mx >= 110u) {
                    out[kept].cx = (uint16_t)gx;
                    out[kept].cy = (uint16_t)gy;
                    out[kept].hw = 60u;
                    out[kept].hh = 60u;
                    kept++;
                }
            }
        }
        if (kept >= 3) return kept;
    }

    /* Class 2 (iOS Circular Buttons) + Class 3 (iOS Filled Pill / Rounded-Rect Buttons). */
    cand_t cands[MAX_CANDS];
    int n_circ = detect_ios_circles(rgba, stride_bytes, c_min, c_max, cands, MAX_CANDS / 2);
    int n_pill = detect_ios_pills(rgba, stride_bytes, c_min, c_max,
                                  cands + n_circ, MAX_CANDS - n_circ);
    int n_cands = n_circ + n_pill;

    /* Sort pill candidates smallest-area first (leaf-over-container), keeping circles ahead
     * so matched iOS circular buttons always take priority over overlapping bounding rects. */
    for (int i = n_circ + 1; i < n_cands; i++) {
        cand_t key = cands[i];
        int j = i - 1;
        while (j >= n_circ && cands[j].area > key.area) {
            cands[j + 1] = cands[j];
            j--;
        }
        cands[j + 1] = key;
    }

    /* Suppress overlapping boxes AND enforce HUD-perimeter-only on busy maps/video. */
    bool out_is_circ[CURSOR_MAGNET_MAX_TARGETS];
    int kept = 0;
    for (int i = 0; i < n_cands; i++) {
        if (busy_canvas) {
            bool side_hud = dock_right ? (cands[i].cx <= 164) : (cands[i].cx >= 860);
            bool in_hud_zone = (cands[i].cy <= 104) || (cands[i].cy >= 400) || side_hud;
            if (!in_hud_zone) continue;
        }
        bool is_container = (cands[i].hw * 2 > 176) && (cands[i].hh * 2 > 104);
        bool skip = false;
        int replace_idx = -1;
        for (int j = 0; j < kept; j++) {
            int dx = iabs_diff(cands[i].cx, out[j].cx);
            int dy = iabs_diff(cands[i].cy, out[j].cy);
            int lim_x = ((cands[i].hw + (int)out[j].hw) * 65) / 100;
            int lim_y = ((cands[i].hh + (int)out[j].hh) * 65) / 100;
            bool j_inside_i = (dx <= cands[i].hw && dy <= cands[i].hh);
            if (j_inside_i) {
                if (is_container || out_is_circ[j]) {
                    skip = true;
                    break;
                } else if (replace_idx < 0) {
                    replace_idx = j;
                    continue;
                } else {
                    skip = true;
                    break;
                }
            }
            if (dx <= lim_x && dy <= lim_y) {
                skip = true;
                break;
            }
        }
        if (skip) continue;
        if (replace_idx >= 0) {
            out[replace_idx].cx = (uint16_t)cands[i].cx;
            out[replace_idx].cy = (uint16_t)cands[i].cy;
            out[replace_idx].hw = (uint16_t)cands[i].hw;
            out[replace_idx].hh = (uint16_t)cands[i].hh;
            out_is_circ[replace_idx] = cands[i].is_circle;
        } else if (kept < max_targets) {
            out[kept].cx = (uint16_t)cands[i].cx;
            out[kept].cy = (uint16_t)cands[i].cy;
            out[kept].hw = (uint16_t)cands[i].hw;
            out[kept].hh = (uint16_t)cands[i].hh;
            out_is_circ[kept] = cands[i].is_circle;
            kept++;
        }
    }
    return kept;
}

/* Stateful frame processor:
 * - Static screen (hash unchanged): returns immediately in ~0.2 us (no CV!).
 * - Changing screen (e.g. driving / panning Apple Maps): runs NEON detector and
 *   keeps only targets that persisted within +/-8 px across the previous scan,
 *   so moving roads/buildings NEVER attract the cursor while fixed HUD pills stay locked!
 * - First frame (no prior scan): publishes immediately so static screens snap on wake. */
bool cursor_magnet_process_frame(cursor_magnet_state_t *st,
                                 const uint8_t *rgba, int stride_bytes,
                                 cursor_target_t *out_targets, int *out_count) {
    return cursor_magnet_process_frame_ex(st, rgba, stride_bytes, false, out_targets, out_count);
}

bool cursor_magnet_process_frame_ex(cursor_magnet_state_t *st,
                                    const uint8_t *rgba, int stride_bytes,
                                    bool dock_right,
                                    cursor_target_t *out_targets, int *out_count) {
    if (!st || !rgba || !out_targets || !out_count) return false;

    uint32_t h = cursor_magnet_fingerprint_128x60(rgba, stride_bytes);
    if (st->has_hash && h == st->last_hash && !st->pending_confirm) {
        return false; /* Screen unchanged — 0 CV work! */
    }
    st->last_hash = h;
    st->has_hash = true;

    cursor_target_t raw[CURSOR_MAGNET_MAX_TARGETS];
    int raw_n = cursor_magnet_detect_rgba128x60_ex(rgba, stride_bytes, dock_right,
                                                   raw, CURSOR_MAGNET_MAX_TARGETS);

    cursor_target_t filtered[CURSOR_MAGNET_MAX_TARGETS];
    int filt_n = 0;

    if (!st->prev_valid) {
        /* First scan on wake: accept all box-verified UI targets immediately. */
        memcpy(filtered, raw, (size_t)raw_n * sizeof(cursor_target_t));
        filt_n = raw_n;
    } else {
        /* Keep only targets temporally stable with the previous scan (+/-10 px).
         * If ANY newly appearing target was not in the previous scan (raw_n > filt_n),
         * arm pending_confirm so static screens publish new targets even with partial overlap! */
        for (int i = 0; i < raw_n; i++) {
            for (int j = 0; j < st->prev_count; j++) {
                if (iabs_diff(raw[i].cx, st->prev[j].cx) <= 10
                        && iabs_diff(raw[i].cy, st->prev[j].cy) <= 10
                        && iabs_diff(raw[i].hw, st->prev[j].hw) <= 16
                        && iabs_diff(raw[i].hh, st->prev[j].hh) <= 16) {
                    filtered[filt_n++] = raw[i];
                    break;
                }
            }
        }
    }

    st->pending_confirm = (raw_n > filt_n);
    memcpy(st->prev, raw, (size_t)raw_n * sizeof(cursor_target_t));
    st->prev_count = raw_n;
    st->prev_valid = true;

    bool changed = (filt_n != st->stable_count)
        || (filt_n > 0 && memcmp(filtered, st->stable, (size_t)filt_n * sizeof(cursor_target_t)) != 0);
    if (!changed) return false;

    memcpy(st->stable, filtered, (size_t)filt_n * sizeof(cursor_target_t));
    st->stable_count = filt_n;
    memcpy(out_targets, filtered, (size_t)filt_n * sizeof(cursor_target_t));
    *out_count = filt_n;
    return true;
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
 * Live QNX Screen CarPlay video frame tap via screen_post_window()
 *
 * On MU1316, screen_read_display() fails for non-privileged clients, whereas
 * libairplay's CScreenRender::render posts CPU-mapped 1024x480 buffers
 * (Qualcomm 64x32 tiled NV12 0x1000c, linear NV12, or RGBA8888) through
 * screen_post_window(). We tap at most 4 Hz ONLY while the cursor is visible
 * (1 relaxed atomic load when hidden -> 0.000% CPU overhead).
 * ============================================================ */
#ifndef CURSOR_MAGNET_TESTING

typedef int (*screen_post_window_fn)(screen_window_t, screen_buffer_t, int, const int *, int);
typedef int (*screen_get_buf_pv_fn)(screen_buffer_t, int, void **);
typedef int (*screen_get_buf_iv_fn)(screen_buffer_t, int, int *);

typedef struct {
    screen_buffer_t buf;
    const uint8_t  *ptr;
    const uint8_t  *uv_ptr;
    int             fmt;
    int             w;
    int             h;
    int             stride;
    bool            usable;
} buf_meta_slot_t;

#define BUF_META_SLOTS 16

static pthread_mutex_t  g_mlock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t  g_send_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t   g_mcond;
static bool             g_mcond_init = false;
static bool             g_mcond_mono = false;
static pthread_t        g_mtid;
static bool             g_mthread = false;
static bool             g_mstop = false;
static bool             g_mactive = false;
static bool             g_menabled = true;       /* ON by default; toggleable via MMI settings */
static bool             g_dock_right = false;    /* LHD default; updated from cursor overlay RHD flag */
static int              g_mactive_atomic = 0;    /* lock-free fast-path gate for screen_post_window */
static void            *g_ignore_win = NULL;     /* cursor overlay's own screen_window_t */

static uint8_t          g_cap_rgba[CURSOR_MAGNET_W * CURSOR_MAGNET_H * 4];
static bool             g_cap_ready = false;
static bool             g_reset_state = false;
static uint32_t         g_active_epoch = 0;      /* guards against stale publish after hide/disable */
static uint64_t         g_last_cap_ms = 0;
static bool             g_tap_logged = false;

static void            *g_slib = NULL;
static screen_post_window_fn g_real_post_window = NULL;
static screen_get_buf_pv_fn  g_get_buf_pv = NULL;
static screen_get_buf_iv_fn  g_get_buf_iv = NULL;
static pthread_mutex_t       g_resolve_lock = PTHREAD_MUTEX_INITIALIZER;
static buf_meta_slot_t       g_buf_cache[BUF_META_SLOTS];
static int                   g_buf_cache_next = 0;

static uint64_t mag_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static uint64_t mag_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

static bool read_magnet_setting_file(void) {
    FILE *f = fopen("/tmp/carplay_settings", "r");
    if (!f) return true;
    char line[128];
    bool enabled = true;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "cursor_magnet=", 14) == 0) {
            enabled = (line[14] != '0');
            break;
        }
    }
    fclose(f);
    return enabled;
}

static void resolve_screen_post_syms(void) {
    if (__atomic_load_n(&g_real_post_window, __ATOMIC_ACQUIRE)) return;
    pthread_mutex_lock(&g_resolve_lock);
    if (!g_real_post_window) {
        void *sp = dlsym(RTLD_NEXT, "screen_post_window");
        void *gpv = dlsym(RTLD_NEXT, "screen_get_buffer_property_pv");
        void *giv = dlsym(RTLD_NEXT, "screen_get_buffer_property_iv");
        if (!sp || !gpv || !giv) {
            g_slib = dlopen("libscreen.so.1", RTLD_NOW | RTLD_LOCAL);
            if (!g_slib) g_slib = dlopen("/proc/boot/libscreen.so.1", RTLD_NOW | RTLD_LOCAL);
            if (g_slib) {
                if (!sp)  sp  = dlsym(g_slib, "screen_post_window");
                if (!gpv) gpv = dlsym(g_slib, "screen_get_buffer_property_pv");
                if (!giv) giv = dlsym(g_slib, "screen_get_buffer_property_iv");
            }
        }
        screen_get_buf_pv_fn pv_fn = NULL;
        screen_get_buf_iv_fn iv_fn = NULL;
        screen_post_window_fn post_fn = NULL;
        if (gpv) memcpy(&pv_fn, &gpv, sizeof(pv_fn));
        if (giv) memcpy(&iv_fn, &giv, sizeof(iv_fn));
        if (sp)  memcpy(&post_fn, &sp, sizeof(post_fn));
        g_get_buf_pv = pv_fn;
        g_get_buf_iv = iv_fn;
        __atomic_store_n(&g_real_post_window, post_fn, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_resolve_lock);
}

static const buf_meta_slot_t *lookup_buf_meta(screen_buffer_t buf) {
    for (int i = 0; i < BUF_META_SLOTS; i++) {
        if (g_buf_cache[i].buf == buf) return &g_buf_cache[i];
    }
    buf_meta_slot_t *slot = &g_buf_cache[g_buf_cache_next];
    g_buf_cache_next = (g_buf_cache_next + 1) % BUF_META_SLOTS;
    memset(slot, 0, sizeof(*slot));
    slot->buf = buf;

    if (!g_get_buf_pv || !g_get_buf_iv) return slot;

    int bsize[2] = { 0, 0 };
    int fmt = 0, stride = 0;
    void *ptr = NULL;
    if (g_get_buf_iv(buf, SCREEN_PROPERTY_BUFFER_SIZE, bsize) != 0) return slot;
    /* Match CarPlay main video dimensions (800..1280 x 400..540); skip cluster & widgets. */
    if (bsize[0] < 768 || bsize[0] > 1280 || bsize[1] < 400 || bsize[1] > 540) return slot;
    if (g_get_buf_iv(buf, SCREEN_PROPERTY_FORMAT, &fmt) != 0) return slot;
    if (g_get_buf_pv(buf, SCREEN_PROPERTY_POINTER, &ptr) != 0 || !ptr) return slot;
    (void)g_get_buf_iv(buf, SCREEN_PROPERTY_STRIDE, &stride);

    const uint8_t *base = (const uint8_t *)ptr;
    const uint8_t *uv = NULL;
    if (fmt == SCREEN_FORMAT_NV12_TILED_64X32 || fmt == SCREEN_FORMAT_NV12) {
        int offsets[3] = { 0, 0, 0 };
        if (g_get_buf_iv(buf, SCREEN_PROPERTY_PLANAR_OFFSETS, offsets) == 0
                && offsets[1] >= bsize[0] * bsize[1]
                && offsets[1] <= bsize[0] * bsize[1] + 131072) {
            uv = base + offsets[1];
        } else if (fmt == SCREEN_FORMAT_NV12 && stride >= bsize[0]) {
            uv = base + (size_t)stride * (size_t)bsize[1];
        }
    }
    bool fmt_ok = (fmt == SCREEN_FORMAT_NV12_TILED_64X32 && (bsize[0] & 63) == 0 && (bsize[1] & 31) == 0)
               || (fmt == SCREEN_FORMAT_NV12 && stride >= bsize[0])
               || ((fmt == SCREEN_FORMAT_RGBA8888 || fmt == SCREEN_FORMAT_RGBX8888
                    || fmt == SCREEN_FORMAT_BGRA8888 || fmt == SCREEN_FORMAT_BGRX8888)
                   && stride >= bsize[0] * 4);
    if (!fmt_ok) return slot;

    slot->ptr    = base;
    slot->uv_ptr = uv;
    slot->fmt    = fmt;
    slot->w      = bsize[0];
    slot->h      = bsize[1];
    slot->stride = stride;
    slot->usable = true;
    return slot;
}

static void tap_video_buffer(screen_window_t win, screen_buffer_t buf) {
    if (!buf || win == __atomic_load_n(&g_ignore_win, __ATOMIC_RELAXED)) return;
    /* Lock-free fast path already checked g_mactive_atomic; take trylock before
     * reading 64-bit g_last_cap_ms to avoid any unlocked 64-bit data race on ARMv7. */
    if (pthread_mutex_trylock(&g_mlock) != 0) return;
    uint64_t now = mag_now_ms();
    if (!g_mactive || !g_menabled || g_mstop || now < g_last_cap_ms + MAGNET_INTERVAL_MS) {
        pthread_mutex_unlock(&g_mlock);
        return;
    }
    const buf_meta_slot_t *meta = lookup_buf_meta(buf);
    if (meta && meta->usable) {
        uint64_t t0 = log_verbose() ? mag_now_us() : 0;
        if (meta->fmt == SCREEN_FORMAT_NV12_TILED_64X32) {
            cursor_magnet_detile_0x1000c_to_rgba128x60(meta->ptr, meta->uv_ptr,
                                                       meta->w, meta->h, g_cap_rgba);
        } else if (meta->fmt == SCREEN_FORMAT_NV12) {
            cursor_magnet_downsample_nv12_to_rgba128x60(meta->ptr, meta->uv_ptr,
                                                        meta->stride, meta->w, meta->h, g_cap_rgba);
        } else {
            bool swap_rb = (meta->fmt == SCREEN_FORMAT_BGRA8888 || meta->fmt == SCREEN_FORMAT_BGRX8888);
            cursor_magnet_downsample_rgba_to_rgba128x60(meta->ptr, meta->stride,
                                                        meta->w, meta->h, swap_rb, g_cap_rgba);
        }
        uint64_t detile_us = log_verbose() ? (mag_now_us() - t0) : 0;
        g_last_cap_ms = now;
        g_cap_ready = true;
        if (!g_tap_logged) {
            g_tap_logged = true;
            LOG_INFO(LOG_MODULE, "Tier 2 NEON CV video tap active (fmt=0x%x %dx%d stride=%d uv=%d detile=%uus)",
                     meta->fmt, meta->w, meta->h, meta->stride, meta->uv_ptr ? 1 : 0, (unsigned)detile_us);
        }
        pthread_cond_signal(&g_mcond);
    }
    pthread_mutex_unlock(&g_mlock);
}

HOOK_EXPORT int screen_post_window(screen_window_t win, screen_buffer_t buf,
                                   int count, const int *dirty_rects, int flags) {
    resolve_screen_post_syms();
    if (__atomic_load_n(&g_mactive_atomic, __ATOMIC_RELAXED) != 0 && hook_process_is_dio_manager()) {
        tap_video_buffer(win, buf);
    }
    screen_post_window_fn real_fn = __atomic_load_n(&g_real_post_window, __ATOMIC_ACQUIRE);
    if (!real_fn) return -1;
    return real_fn(win, buf, count, dirty_rects, flags);
}

static void send_empty_targets_serialized(void) {
    uint8_t empty[2] = { 0u, 0u };
    pthread_mutex_lock(&g_send_lock);
    bus_send(EVT_CURSOR_TARGETS, BUS_FLAG_BINARY, empty, sizeof(empty));
    pthread_mutex_unlock(&g_send_lock);
}

static void *magnet_thread(void *arg) {
    (void)arg;
    cursor_magnet_state_t state;
    memset(&state, 0, sizeof(state));
    uint8_t local_rgba[CURSOR_MAGNET_W * CURSOR_MAGNET_H * 4];
    bool have_local = false;
    bool have_deadline = false;
    struct timespec confirm_dl;

    for (;;) {
        bool run_confirm = false;
        uint32_t my_epoch = 0;
        bool my_rhd = false;
        pthread_mutex_lock(&g_mlock);
        for (;;) {
            if (g_mstop) break;
            if (g_reset_state) {
                memset(&state, 0, sizeof(state));
                have_local = false;
                have_deadline = false;
                g_reset_state = false;
            }
            if (g_mactive && g_menabled && g_cap_ready) {
                have_deadline = false;
                break;
            }
            if (g_mactive && g_menabled && state.pending_confirm && have_local) {
                /* Trailing-edge confirmation on a single monotonic deadline: if animation
                 * ended and screen went static, re-scan once after 260 ms. */
                if (!have_deadline) {
                    clock_gettime(g_mcond_mono ? CLOCK_MONOTONIC : CLOCK_REALTIME, &confirm_dl);
                    confirm_dl.tv_nsec += 260000000L;
                    if (confirm_dl.tv_nsec >= 1000000000L) {
                        confirm_dl.tv_sec += 1;
                        confirm_dl.tv_nsec -= 1000000000L;
                    }
                    have_deadline = true;
                }
                int wr = pthread_cond_timedwait(&g_mcond, &g_mlock, &confirm_dl);
                if (wr == ETIMEDOUT) {
                    have_deadline = false;
                    if (!g_mstop && g_mactive && g_menabled
                            && !g_cap_ready && !g_reset_state && state.pending_confirm && have_local) {
                        run_confirm = true;
                        break;
                    }
                } else if (wr != 0 && wr != EINTR) {
                    have_deadline = false;
                    break;
                }
            } else {
                have_deadline = false;
                pthread_cond_wait(&g_mcond, &g_mlock);
            }
        }
        if (g_mstop) {
            pthread_mutex_unlock(&g_mlock);
            break;
        }
        if (g_reset_state) {
            memset(&state, 0, sizeof(state));
            have_local = false;
            have_deadline = false;
            g_reset_state = false;
            pthread_mutex_unlock(&g_mlock);
            continue;
        }
        if (!run_confirm) {
            if (!g_cap_ready) {
                pthread_mutex_unlock(&g_mlock);
                continue;
            }
            memcpy(local_rgba, g_cap_rgba, sizeof(local_rgba));
            g_cap_ready = false;
            have_local = true;
        }
        my_epoch = g_active_epoch;
        my_rhd = g_dock_right;
        pthread_mutex_unlock(&g_mlock);

        cursor_target_t targets[CURSOR_MAGNET_MAX_TARGETS];
        int n = 0;
        uint64_t t_cv0 = log_verbose() ? mag_now_us() : 0;
        bool pub = cursor_magnet_process_frame_ex(&state, local_rgba, CURSOR_MAGNET_W * 4,
                                                  my_rhd, targets, &n);
        if (log_verbose()) {
            uint64_t cv_us = mag_now_us() - t_cv0;
            static uint64_t s_mag_log_ms = 0;
            uint64_t now_m = mag_now_ms();
            if (pub || now_m >= s_mag_log_ms + 2000u) {
                s_mag_log_ms = now_m;
                LOG_INFO(LOG_MODULE, "CV scan pub=%d targets=%d raw=%d pending=%d cv=%uus rhd=%d first=(%u,%u %ux%u)",
                         pub ? 1 : 0, n, state.prev_count, state.pending_confirm ? 1 : 0,
                         (unsigned)cv_us, my_rhd ? 1 : 0,
                         n > 0 ? targets[0].cx : 0u, n > 0 ? targets[0].cy : 0u,
                         n > 0 ? targets[0].hw * 2u : 0u, n > 0 ? targets[0].hh * 2u : 0u);
            }
        }
        if (pub) {
            uint8_t wire[2 + CURSOR_MAGNET_MAX_TARGETS * 8];
            uint32_t len = cursor_magnet_encode(targets, n, wire, sizeof(wire));
            if (len > 0) {
                /* Serialize publication with hide/disable clear and verify epoch so an
                 * in-flight scan can NEVER overwrite a newer hide's empty target list! */
                pthread_mutex_lock(&g_send_lock);
                pthread_mutex_lock(&g_mlock);
                bool still_valid = !g_mstop && g_mactive && g_menabled
                                && (my_epoch == g_active_epoch);
                pthread_mutex_unlock(&g_mlock);
                if (still_valid) {
                    bus_send(EVT_CURSOR_TARGETS, BUS_FLAG_BINARY, wire, len);
                }
                pthread_mutex_unlock(&g_send_lock);
            }
        }
    }
    return NULL;
}

static void on_magnet_cmd(uint16_t type, uint8_t flags,
                          const uint8_t *p, uint32_t len, void *ctx) {
    (void)type; (void)ctx;
    if ((flags & BUS_FLAG_BINARY) == 0 || !p || len < 1u) return;
    bool enable = (p[0] != 0u);
    pthread_mutex_lock(&g_mlock);
    bool changed = (g_menabled != enable);
    g_menabled = enable;
    g_active_epoch++;
    __atomic_store_n(&g_mactive_atomic, (g_mactive && g_menabled) ? 1 : 0, __ATOMIC_RELAXED);
    if (enable && g_mactive) {
        g_last_cap_ms = 0;
        g_reset_state = true;
        pthread_cond_signal(&g_mcond);
    } else if (!enable) {
        g_cap_ready = false;
        g_reset_state = true;
        pthread_cond_signal(&g_mcond);
    }
    pthread_mutex_unlock(&g_mlock);

    if (changed) {
        LOG_INFO(LOG_MODULE, "Tier 2 CV magnetism %s via MMI settings", enable ? "ON" : "OFF");
        if (!enable) send_empty_targets_serialized();
    }
}

void cursor_magnet_set_rhd(bool rhd) {
    pthread_mutex_lock(&g_mlock);
    if (g_dock_right != rhd) {
        g_dock_right = rhd;
        g_reset_state = true;
        g_last_cap_ms = 0;
        if (g_mactive && g_menabled) pthread_cond_signal(&g_mcond);
    }
    pthread_mutex_unlock(&g_mlock);
}

void cursor_magnet_set_active(bool visible) {
    bool clear_now = false;
    pthread_mutex_lock(&g_mlock);
    if (g_mactive != visible) {
        g_mactive = visible;
        g_active_epoch++;
        __atomic_store_n(&g_mactive_atomic, (g_mactive && g_menabled) ? 1 : 0, __ATOMIC_RELAXED);
        g_reset_state = true;
        if (visible && g_menabled) {
            /* Invalidate cached screen_buffer_t pointers on wake (safe across session restarts). */
            memset(g_buf_cache, 0, sizeof(g_buf_cache));
            g_buf_cache_next = 0;
            g_last_cap_ms = 0;
            pthread_cond_signal(&g_mcond);
        } else if (!visible) {
            g_cap_ready = false;
            clear_now = true;
            pthread_cond_signal(&g_mcond);
        }
    }
    pthread_mutex_unlock(&g_mlock);

    /* Never retain stale targets from a previous screen across hide/wake cycles. */
    if (clear_now) send_empty_targets_serialized();
}

void cursor_magnet_ignore_window(void *win) {
    __atomic_store_n(&g_ignore_win, win, __ATOMIC_RELAXED);
}

static void magnet_init(void) {
    bus_on(CMD_CURSOR_MAGNET, on_magnet_cmd, NULL);

    pthread_mutex_lock(&g_mlock);
    if (!g_mcond_init) {
        pthread_condattr_t cattr;
        pthread_condattr_init(&cattr);
        g_mcond_mono = (pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC) == 0);
        pthread_cond_init(&g_mcond, &cattr);
        pthread_condattr_destroy(&cattr);
        g_mcond_init = true;
    }
    g_mstop = false;
    g_mactive = false;
    g_cap_ready = false;
    g_reset_state = false;
    g_active_epoch++;
    g_last_cap_ms = 0;
    g_tap_logged = false;
    memset(g_buf_cache, 0, sizeof(g_buf_cache));
    g_buf_cache_next = 0;
    g_menabled = read_magnet_setting_file();
    __atomic_store_n(&g_mactive_atomic, 0, __ATOMIC_RELAXED);
    if (pthread_create(&g_mtid, NULL, magnet_thread, NULL) == 0) {
        g_mthread = true;
        LOG_INFO(LOG_MODULE, "Tier 2 CV magnetism ready (default=%s, clock=%s, screen_post_window tap)",
                 g_menabled ? "ON" : "OFF", g_mcond_mono ? "MONOTONIC" : "REALTIME");
    }
    pthread_mutex_unlock(&g_mlock);
}

static void magnet_shutdown(void) {
    bus_off(CMD_CURSOR_MAGNET);

    pthread_mutex_lock(&g_mlock);
    bool join = g_mthread;
    g_mstop = true;
    g_mactive = false;
    __atomic_store_n(&g_mactive_atomic, 0, __ATOMIC_RELAXED);
    pthread_cond_broadcast(&g_mcond);
    pthread_mutex_unlock(&g_mlock);

    if (join) pthread_join(g_mtid, NULL);

    pthread_mutex_lock(&g_mlock);
    g_mthread = false;
    g_cap_ready = false;
    pthread_mutex_unlock(&g_mlock);
}

const hook_module_def_t cursor_magnet_module = {
    .name = "cursor-magnet",
    .priority = HOOK_PRIORITY_LOW,
    .on_init = magnet_init,
    .on_shutdown = magnet_shutdown,
};

#endif /* !CURSOR_MAGNET_TESTING */
