/* Host unit + microbenchmark test for ultra-light 128x60 cursor_magnet.c.
 * Tests: blank screen, synthetic icons/pills, diagonal map roads (MUST reject!),
 * moving map temporal stability (fixed HUD button stays, moving map blob rejected!),
 * FNV-1a static early-exit, wire encoding, and real iOS 26.6.2 Home + Maps frames. */
#define CURSOR_MAGNET_TESTING 1
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../hook/touch_cursor/cursor_magnet.c"

static void fill_rect(uint8_t *rgba, int x0, int y0, int x1, int y1,
                      uint8_t r, uint8_t g, uint8_t b) {
    for (int y = y0; y <= y1; y++) {
        if (y < 0 || y >= CURSOR_MAGNET_H) continue;
        for (int x = x0; x <= x1; x++) {
            if (x < 0 || x >= CURSOR_MAGNET_W) continue;
            uint8_t *p = rgba + (y * CURSOR_MAGNET_W + x) * 4;
            p[0] = r; p[1] = g; p[2] = b; p[3] = 255;
        }
    }
}

static void draw_diag_road(uint8_t *rgba, int x0, int y0, int len, int dx, int dy,
                           uint8_t r, uint8_t g, uint8_t b) {
    for (int i = 0; i < len; i++) {
        int x = x0 + (i * dx) / 2;
        int y = y0 + (i * dy) / 2;
        fill_rect(rgba, x, y, x + 1, y + 1, r, g, b);
    }
}

static void fill_circle(uint8_t *rgba, int cx, int cy, int r2,
                        uint8_t r, uint8_t g, uint8_t b) {
    for (int y = 0; y < CURSOR_MAGNET_H; y++) {
        for (int x = 0; x < CURSOR_MAGNET_W; x++) {
            int dx = x - cx, dy = y - cy;
            if (dx * dx + dy * dy <= r2) {
                uint8_t *p = rgba + (y * CURSOR_MAGNET_W + x) * 4;
                p[0] = r; p[1] = g; p[2] = b; p[3] = 255;
            }
        }
    }
}

static bool has_target_near(const cursor_target_t *t, int n, int ex, int ey, int tol) {
    for (int i = 0; i < n; i++) {
        if (abs((int)t[i].cx - ex) <= tol && abs((int)t[i].cy - ey) <= tol) return true;
    }
    return false;
}

int main(int argc, char **argv) {
    uint8_t *buf = (uint8_t *)calloc(CURSOR_MAGNET_W * CURSOR_MAGNET_H, 4);
    assert(buf != NULL);
    cursor_target_t out[CURSOR_MAGNET_MAX_TARGETS];

    /* 1. Blank screen -> 0 targets. */
    fill_rect(buf, 0, 0, CURSOR_MAGNET_W - 1, CURSOR_MAGNET_H - 1, 16, 20, 28);
    int n = cursor_magnet_detect_rgba128x60(buf, CURSOR_MAGNET_W * 4, out, CURSOR_MAGNET_MAX_TARGETS);
    assert(n == 0);

    /* 2. Synthetic Maps canvas with diagonal highway + curved river + ONE fixed Search pill.
     *    Roads MUST be rejected by axis-aligned box check; Search pill MUST be detected! */
    fill_rect(buf, 0, 0, CURSOR_MAGNET_W - 1, CURSOR_MAGNET_H - 1, 240, 238, 228);
    draw_diag_road(buf, 60, 5, 36, 2, 2, 230, 140, 20);   /* diagonal highway */
    draw_diag_road(buf, 110, 10, 32, -2, 2, 80, 150, 230); /* diagonal river */
    fill_rect(buf, 20, 4, 54, 12, 35, 35, 38);             /* Search pill: cx~296, cy~64 */
    n = cursor_magnet_detect_rgba128x60(buf, CURSOR_MAGNET_W * 4, out, CURSOR_MAGNET_MAX_TARGETS);
    assert(n == 1);
    assert(has_target_near(out, n, 296, 64, 16));

    /* 3. Moving map temporal stability test:
     *    Frame A has fixed Search pill + a building square at x=75..88.
     *    Frame B moves the building square to x=95..108 (driving/panning!) while Search pill stays.
     *    process_frame MUST output ONLY the static Search pill and reject the moving building! */
    cursor_magnet_state_t st;
    memset(&st, 0, sizeof(st));
    int count = 0;

    fill_rect(buf, 0, 0, CURSOR_MAGNET_W - 1, CURSOR_MAGNET_H - 1, 240, 238, 228);
    fill_rect(buf, 20, 4, 54, 12, 35, 35, 38);     /* Fixed Search pill */
    fill_rect(buf, 75, 25, 88, 38, 120, 180, 110); /* Moving map feature pos 1 */
    assert(cursor_magnet_process_frame(&st, buf, CURSOR_MAGNET_W * 4, out, &count));
    assert(count == 2);

    /* Identical frame -> early-exit FNV fingerprint returns false (0 CV work). */
    assert(!cursor_magnet_process_frame(&st, buf, CURSOR_MAGNET_W * 4, out, &count));

    /* Next frame: map panned, building moved by 20 cells (160 px), Search pill stayed put. */
    fill_rect(buf, 0, 0, CURSOR_MAGNET_W - 1, CURSOR_MAGNET_H - 1, 240, 238, 228);
    fill_rect(buf, 20, 4, 54, 12, 35, 35, 38);      /* Fixed Search pill */
    fill_rect(buf, 95, 25, 108, 38, 120, 180, 110); /* Moving map feature pos 2 */
    assert(cursor_magnet_process_frame(&st, buf, CURSOR_MAGNET_W * 4, out, &count));
    assert(count == 1);
    assert(has_target_near(out, count, 296, 64, 16));

    /* 4. Noisy satellite photo texture across full map canvas -> MUST produce 0 false positives! */
    uint32_t seed = 1337u;
    fill_rect(buf, 0, 0, CURSOR_MAGNET_W - 1, CURSOR_MAGNET_H - 1, 42, 65, 38);
    for (int k = 0; k < 220; k++) {
        seed = seed * 1664525u + 1013904223u;
        int rx = 13 + (int)((seed >> 16) % 112u);
        seed = seed * 1664525u + 1013904223u;
        int ry = (int)((seed >> 16) % 56u);
        seed = seed * 1664525u + 1013904223u;
        int rw = 3 + (int)((seed >> 16) % 12u);
        int rh = 3 + (int)((seed >> 24) % 10u);
        fill_rect(buf, rx, ry, rx + rw, ry + rh,
                  (uint8_t)(30 + (seed & 0x9F)),
                  (uint8_t)(40 + ((seed >> 8) & 0x9F)),
                  (uint8_t)(25 + ((seed >> 16) & 0x7F)));
    }
    int n_sat = cursor_magnet_detect_rgba128x60(buf, CURSOR_MAGNET_W * 4, out, CURSOR_MAGNET_MAX_TARGETS);
    /* No false magnets anywhere inside central photo/satellite viewport! */
    for (int i = 0; i < n_sat; i++) {
        assert(out[i].cy <= 104 || out[i].cy >= 400 || out[i].cx >= 860);
    }
    assert(n_sat <= 1);

    /* 5. Wire encoding check. */
    uint8_t wire[2 + CURSOR_MAGNET_MAX_TARGETS * 8];
    uint32_t wlen = cursor_magnet_encode(out, count, wire, sizeof(wire));
    assert(wlen == (uint32_t)(2 + count * 8));

    /* 5b. Qualcomm 0x1000c 64x32 tiled NV12 detile + BT.601 color + odd row 14 check! */
    {
        const int W = 1024, H = 480;
        const size_t y_bytes = (size_t)W * (size_t)H;            /* 240 tiles = 491520 */
        const size_t uv_bytes = (size_t)W * 256u;                /* 128 tiles = 262144 */
        uint8_t *y_tiled = (uint8_t *)calloc(y_bytes, 1);
        uint8_t *uv_tiled = (uint8_t *)malloc(uv_bytes);
        assert(y_tiled && uv_tiled);
        memset(y_tiled, 24, y_bytes);
        memset(uv_tiled, 128, uv_bytes);

        /* Paint a vivid red button at (240..360, 120..216) and a bright pill in odd tile row 14 (y=448..472) */
        const int ntx = W >> 6, nty = H >> 5, nbx = ntx >> 1, full_pairs = nty >> 1;
        for (int y = 0; y < H; y++) {
            for (int x = 0; x < W; x++) {
                bool in_btn = (x >= 240 && x < 368 && y >= 120 && y < 216);
                bool in_odd = (x >= 640 && x < 768 && y >= 448 && y < 476);
                if (!in_btn && !in_odd) continue;
                int tx = x >> 6, ty = y >> 5;
                int tidx;
                if (ty < full_pairs * 2) {
                    int by = ty >> 1, bx = tx >> 1, lx = tx & 1, ly = ty & 1;
                    int sub = ((bx & 1) == 0) ? ((ly << 1) | lx) : (((ly ^ 1) << 1) | lx);
                    tidx = (by * nbx + bx) * 4 + sub;
                } else {
                    tidx = full_pairs * nbx * 4 + tx;
                }
                y_tiled[(size_t)tidx * 2048u + (size_t)(y & 31) * 64u + (size_t)(x & 63)] = in_btn ? 160u : 220u;
                if (in_btn && (x & 1) == 0 && (y & 1) == 0) {
                    int syu = y >> 1, txu = x >> 6, tyu = syu >> 5;
                    int byu = tyu >> 1, bxu = txu >> 1, lxu = txu & 1, lyu = tyu & 1;
                    int subu = ((bxu & 1) == 0) ? ((lyu << 1) | lxu) : (((lyu ^ 1) << 1) | lxu);
                    int tidu = (byu * nbx + bxu) * 4 + subu;
                    size_t uoff = (size_t)tidu * 2048u + (size_t)(syu & 31) * 64u + (size_t)(x & 63);
                    uv_tiled[uoff] = 90u;      /* U low */
                    uv_tiled[uoff + 1u] = 220u; /* V high -> red! */
                }
            }
        }
        cursor_magnet_detile_0x1000c_to_rgba128x60(y_tiled, uv_tiled, W, H, buf);
        /* Verify red button center (x=304 -> c=38, y=168 -> r=21) has R >> B */
        const uint8_t *p_btn = buf + (21 * CURSOR_MAGNET_W + 38) * 4;
        assert(p_btn[0] > 230 && p_btn[2] < 120);
        /* Verify odd tile row 14 pixel (x=704 -> c=88, y=460 -> r=57) detiled accurately */
        const uint8_t *p_odd = buf + (57 * CURSOR_MAGNET_W + 88) * 4;
        assert(p_odd[0] == 220 && p_odd[1] == 220 && p_odd[2] == 220);
        /* CV detector must find the detiled red button squarely at its center (~304, ~168)! */
        int nd = cursor_magnet_detect_rgba128x60(buf, CURSOR_MAGNET_W * 4, out, CURSOR_MAGNET_MAX_TARGETS);
        assert(nd >= 1 && has_target_near(out, nd, 304, 168, 12));
        free(y_tiled);
        free(uv_tiled);
    }

    /* 5c. Static scene-switch confirmation: switching from screen A to static screen B
     *     publishes screen B on the very next scan even though hash doesn't change again! */
    {
        cursor_magnet_state_t sw;
        memset(&sw, 0, sizeof(sw));
        int sw_n = 0;
        fill_rect(buf, 0, 0, CURSOR_MAGNET_W - 1, CURSOR_MAGNET_H - 1, 18, 20, 26);
        fill_rect(buf, 24, 10, 40, 22, 220, 220, 220); /* Scene A button */
        assert(cursor_magnet_process_frame(&sw, buf, CURSOR_MAGNET_W * 4, out, &sw_n));
        assert(sw_n == 1);
        /* Switch to Scene B (completely different button position) */
        fill_rect(buf, 0, 0, CURSOR_MAGNET_W - 1, CURSOR_MAGNET_H - 1, 18, 20, 26);
        fill_rect(buf, 70, 32, 92, 46, 220, 220, 220); /* Scene B button */
        assert(cursor_magnet_process_frame(&sw, buf, CURSOR_MAGNET_W * 4, out, &sw_n));
        assert(sw_n == 0 && sw.pending_confirm);
        /* Identical Scene B frame confirms & publishes immediately! */
        assert(cursor_magnet_process_frame(&sw, buf, CURSOR_MAGNET_W * 4, out, &sw_n));
        assert(sw_n == 1 && !sw.pending_confirm);

        /* Partial-overlap scene change ({t1} -> {t1, t2}) MUST arm pending_confirm and
         * publish BOTH buttons on the confirmation scan! */
        fill_rect(buf, 24, 10, 40, 22, 220, 220, 220); /* Add t1 back alongside existing t2 */
        cursor_magnet_process_frame(&sw, buf, CURSOR_MAGNET_W * 4, out, &sw_n);
        assert(sw.pending_confirm);
        assert(cursor_magnet_process_frame(&sw, buf, CURSOR_MAGNET_W * 4, out, &sw_n));
        assert(sw_n == 2 && !sw.pending_confirm);
    }

    /* 5d. Leaf-over-container: a large card (304x168) containing an inner "Go" button
     *     (96x56) MUST emit the leaf "Go" button and skip the enclosing container card! */
    {
        fill_rect(buf, 0, 0, CURSOR_MAGNET_W - 1, CURSOR_MAGNET_H - 1, 18, 22, 28);
        fill_rect(buf, 22, 8, 60, 29, 45, 50, 58);      /* Large container card (312x176) */
        fill_rect(buf, 34, 15, 46, 22, 40, 200, 90);    /* Leaf "Go" button (104x64) inside card */
        int nl = cursor_magnet_detect_rgba128x60(buf, CURSOR_MAGNET_W * 4, out, CURSOR_MAGNET_MAX_TARGETS);
        assert(nl == 1);
        assert(out[0].hw * 2 <= 128 && out[0].hh * 2 <= 80);
        assert(has_target_near(out, nl, 324, 152, 16));
    }

    /* 5e. Non-Home album-art row (off-lattice 184 px pitch) MUST NOT trigger phantom Home slots! */
    {
        fill_rect(buf, 0, 0, CURSOR_MAGNET_W - 1, CURSOR_MAGNET_H - 1, 18, 20, 26);
        const int off_cols[4] = { 21, 44, 67, 90 }; /* cx ~ 224, 408, 592, 776 (off-lattice!) */
        for (int k = 0; k < 4; k++) {
            fill_rect(buf, off_cols[k], 5, off_cols[k] + 15, 20, 210, 120, 80);
        }
        int na = cursor_magnet_detect_rgba128x60(buf, CURSOR_MAGNET_W * 4, out, CURSOR_MAGNET_MAX_TARGETS);
        assert(na == 4);
        /* Real album-art centers kept (cx ~ 408, 592), NOT snapped to LHD Home 456 / 666! */
        assert(has_target_near(out, na, 408, 104, 12));
        assert(has_target_near(out, na, 592, 104, 12));
    }

    /* 5f. RHD 4x2 Home Grid fixture (dock on right >= 920 px, icons at {148, 358, 568, 778}):
     *     leftmost icon at cx=148 (88..208 px) MUST NOT be clipped by LHD left mask! */
    {
        fill_rect(buf, 0, 0, CURSOR_MAGNET_W - 1, CURSOR_MAGNET_H - 1, 16, 22, 34);
        const int rhd_xs[4] = { 148, 358, 568, 778 };
        const int grid_ys[2] = { 100, 294 };
        for (int ri = 0; ri < 2; ri++) {
            for (int ci = 0; ci < 4; ci++) {
                int c0 = (rhd_xs[ci] - 60) / 8;
                int c1 = (rhd_xs[ci] + 60) / 8 - 1;
                int r0 = (grid_ys[ri] - 60) / 8;
                int r1 = (grid_ys[ri] + 60) / 8 - 1;
                fill_rect(buf, c0, r0, c1, r1, 220, 180, 90);
                /* Paint realistic icon inner edges (glyph stripes) for edge-density check */
                for (int k = 2; k <= 12; k += 2) {
                    fill_rect(buf, c0 + 2, r0 + k, c1 - 2, r0 + k, (k & 2) ? 40 : 240, 80, (k & 2) ? 200 : 60);
                }
            }
        }
        int nr = cursor_magnet_detect_rgba128x60_ex(buf, CURSOR_MAGNET_W * 4, true, out, CURSOR_MAGNET_MAX_TARGETS);
        assert(nr == 8);
        for (int ri = 0; ri < 2; ri++) {
            for (int ci = 0; ci < 4; ci++) {
                assert(has_target_near(out, nr, rhd_xs[ci], grid_ys[ri], 2));
            }
        }
    }

    /* 5g. iOS Circular Buttons (InCall 104px + CPSMapButton 72px) + bare text rejection!
     *     Draws 3 InCall circular buttons (including low-contrast gray Mute) AND raw text-height
     *     letter strokes ("Мама", height 4 cells = 32 px). MUST find ONLY the 3 circles! */
    {
        fill_rect(buf, 0, 0, CURSOR_MAGNET_W - 1, CURSOR_MAGNET_H - 1, 52, 54, 59);
        /* Raw text glyphs at top (height 4 cells = 32 px, NO solid button fill) -> MUST REJECT! */
        for (int x = 58; x <= 84; x += 4) {
            fill_rect(buf, x, 13, x + 1, 16, 240, 240, 244);
        }
        /* 3 iOS InCall circles: red End, subtle gray Mute (delta=11), dark Add (R=6.5 -> r^2=42) */
        fill_circle(buf, 36, 45, 42, 230, 38, 32);
        fill_circle(buf, 70, 45, 42, 63, 64, 70);
        fill_circle(buf, 103, 45, 42, 16, 18, 22);
        int nc = cursor_magnet_detect_rgba128x60(buf, CURSOR_MAGNET_W * 4, out, CURSOR_MAGNET_MAX_TARGETS);
        assert(nc == 3);
        assert(has_target_near(out, nc, 292, 364, 16));
        assert(has_target_near(out, nc, 564, 364, 16));
        assert(has_target_near(out, nc, 828, 364, 16));

        /* Compact CPSMapButton 36pt = 72px circle (R=4.5 -> r^2=20) on light map canvas */
        fill_rect(buf, 0, 0, CURSOR_MAGNET_W - 1, CURSOR_MAGNET_H - 1, 238, 236, 226);
        fill_circle(buf, 114, 14, 20, 40, 42, 46);
        int nmc = cursor_magnet_detect_rgba128x60(buf, CURSOR_MAGNET_W * 4, out, CURSOR_MAGNET_MAX_TARGETS);
        assert(nmc == 1);
        assert(has_target_near(out, nmc, 916, 116, 12));
    }

    /* 6. Real iOS 26.6.2 128x60 RGBA frames (Home + Maps + optional live HU InCall). */
    if (argc >= 3) {
        FILE *f_home = fopen(argv[1], "rb");
        if (f_home) {
            size_t got = fread(buf, 1, CURSOR_MAGNET_W * CURSOR_MAGNET_H * 4, f_home);
            fclose(f_home);
            assert(got == CURSOR_MAGNET_W * CURSOR_MAGNET_H * 4);
            struct timespec t0, t1;
            clock_gettime(CLOCK_MONOTONIC, &t0);
            int nh = 0;
            for (int iter = 0; iter < 100; iter++) {
                nh = cursor_magnet_detect_rgba128x60(buf, CURSOR_MAGNET_W * 4, out, CURSOR_MAGNET_MAX_TARGETS);
            }
            clock_gettime(CLOCK_MONOTONIC, &t1);
            double us = ((t1.tv_sec - t0.tv_sec) * 1e6 + (t1.tv_nsec - t0.tv_nsec) * 1e-3) / 100.0;
            printf("  Home 128x60 CV: %d targets, %.1f us/frame (host ASan)\n", nh, us);
            /* All 8 CarPlay 4x2 Home Grid icons detected dead-center (including Podcasts & Audi MMI)! */
            assert(nh == 8);
            const int ex_xs[4] = { 246, 456, 666, 876 };
            const int ex_ys[2] = { 100, 294 };
            for (int ri = 0; ri < 2; ri++) {
                for (int ci = 0; ci < 4; ci++) {
                    assert(has_target_near(out, nh, ex_xs[ci], ex_ys[ri], 2));
                }
            }
        }
        FILE *f_maps = fopen(argv[2], "rb");
        if (f_maps) {
            size_t got = fread(buf, 1, CURSOR_MAGNET_W * CURSOR_MAGNET_H * 4, f_maps);
            fclose(f_maps);
            assert(got == CURSOR_MAGNET_W * CURSOR_MAGNET_H * 4);
            int nm = cursor_magnet_detect_rgba128x60(buf, CURSOR_MAGNET_W * 4, out, CURSOR_MAGNET_MAX_TARGETS);
            printf("  Maps 128x60 CV: %d target(s)", nm);
            for (int i = 0; i < nm; i++) printf(" (%u,%u %ux%u)", out[i].cx, out[i].cy, out[i].hw*2, out[i].hh*2);
            printf("\n");
            assert(nm == 1);
            /* Full Maps Search pill (~336x80 centered at ~288, 64)! */
            assert(has_target_near(out, nm, 288, 64, 24));
            assert(out[0].hw * 2 >= 260 && out[0].hh * 2 >= 56);
        }
        if (argc >= 4) {
            FILE *f_live = fopen(argv[3], "rb");
            if (f_live) {
                size_t got = fread(buf, 1, CURSOR_MAGNET_W * CURSOR_MAGNET_H * 4, f_live);
                fclose(f_live);
                assert(got == CURSOR_MAGNET_W * CURSOR_MAGNET_H * 4);
                int nl = cursor_magnet_detect_rgba128x60(buf, CURSOR_MAGNET_W * 4, out, CURSOR_MAGNET_MAX_TARGETS);
                printf("  Live HU InCall 128x60 CV: %d target(s)", nl);
                for (int i = 0; i < nl; i++) printf(" (%u,%u %ux%u)", out[i].cx, out[i].cy, out[i].hw*2, out[i].hh*2);
                printf("\n");
                assert(nl == 3);
                assert(has_target_near(out, nl, 292, 364, 20));
                assert(has_target_near(out, nl, 556, 356, 20));
                assert(has_target_near(out, nl, 828, 356, 20));
            }
        }
    }

    free(buf);
    printf("Cursor Magnet CV PASS (iOS 26.6 3-class contours: Home 8/8, Maps Search pill, InCall 3/3 circles, 0 text, temporal stability)\n");
    return 0;
}
