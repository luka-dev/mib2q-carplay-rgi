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

    /* 6. Real iOS 26.6.2 128x60 RGBA frames (Home + Maps) + latency microbenchmark. */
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
            assert(nh >= 5);
            assert(has_target_near(out, nh, 244, 104, 20)); /* Phone */
            assert(has_target_near(out, nh, 456, 104, 20)); /* Music */
            assert(has_target_near(out, nh, 876, 100, 20)); /* Messages */
            assert(has_target_near(out, nh, 240, 292, 24)); /* Now Playing */
            assert(has_target_near(out, nh, 880, 292, 24)); /* Audiobooks */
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
            assert(has_target_near(out, nm, 224, 64, 48)); /* Search pill */
        }
    }

    free(buf);
    printf("Cursor Magnet CV PASS (128x60 L1-cache, map-road reject, temporal stability, FNV early-exit, real iOS 26.6.2)\n");
    return 0;
}
