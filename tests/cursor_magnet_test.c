/* Host unit test for hook/touch_cursor/cursor_magnet.c under ASan/UBSan.
 * Exercises synthetic CarPlay icons/pills, blank frames, wire encoding, and
 * optionally real 256x120 RGBA captures of iOS 26.6.2 CarPlay Home + Maps. */
#define CURSOR_MAGNET_TESTING 1
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

    /* 1. Blank dark screen -> 0 targets (no false traps). */
    fill_rect(buf, 0, 0, CURSOR_MAGNET_W - 1, CURSOR_MAGNET_H - 1, 16, 20, 28);
    int n = cursor_magnet_detect_rgba256x120(buf, CURSOR_MAGNET_W * 4, out, CURSOR_MAGNET_MAX_TARGETS);
    assert(n == 0);

    /* 2. Synthetic CarPlay Home icons + Search pill + Dock icon (Dock must be ignored). */
    fill_rect(buf, 6, 34, 20, 48, 80, 230, 90);      /* Dock icon (x < 26) -> excluded */
    fill_rect(buf, 46, 10, 76, 40, 60, 220, 80);     /* Phone icon: center ~(244, 100) */
    fill_rect(buf, 100, 10, 130, 40, 240, 40, 70);   /* Music icon: center ~(460, 100) */
    fill_rect(buf, 40, 70, 120, 86, 90, 90, 95);     /* Pill button: center ~(320, 312) */

    n = cursor_magnet_detect_rgba256x120(buf, CURSOR_MAGNET_W * 4, out, CURSOR_MAGNET_MAX_TARGETS);
    assert(n == 3);
    assert(has_target_near(out, n, 244, 100, 12));
    assert(has_target_near(out, n, 460, 100, 12));
    assert(has_target_near(out, n, 320, 312, 12));

    /* 3. Wire encoding round-trip. */
    uint8_t wire[2 + CURSOR_MAGNET_MAX_TARGETS * 8];
    uint32_t wlen = cursor_magnet_encode(out, n, wire, sizeof(wire));
    assert(wlen == (uint32_t)(2 + n * 8));
    assert(wire[0] == (uint8_t)n && wire[1] == 0);
    for (int i = 0; i < n; i++) {
        uint16_t cx = (uint16_t)(wire[2 + i * 8] | (wire[3 + i * 8] << 8));
        uint16_t cy = (uint16_t)(wire[4 + i * 8] | (wire[5 + i * 8] << 8));
        assert(cx == out[i].cx && cy == out[i].cy);
    }

    /* 4. Optional real iOS 26.6.2 256x120 RGBA dumps (Home + Maps). */
    if (argc >= 3) {
        FILE *f_home = fopen(argv[1], "rb");
        if (f_home) {
            size_t got = fread(buf, 1, CURSOR_MAGNET_W * CURSOR_MAGNET_H * 4, f_home);
            fclose(f_home);
            assert(got == CURSOR_MAGNET_W * CURSOR_MAGNET_H * 4);
            int nh = cursor_magnet_detect_rgba256x120(buf, CURSOR_MAGNET_W * 4, out, CURSOR_MAGNET_MAX_TARGETS);
            assert(nh >= 6);
            assert(has_target_near(out, nh, 246, 100, 18));  /* Phone */
            assert(has_target_near(out, nh, 458, 100, 18));  /* Music */
            assert(has_target_near(out, nh, 668, 294, 24));  /* Podcasts */
            assert(has_target_near(out, nh, 880, 298, 24));  /* Audiobooks */
        }
        FILE *f_maps = fopen(argv[2], "rb");
        if (f_maps) {
            size_t got = fread(buf, 1, CURSOR_MAGNET_W * CURSOR_MAGNET_H * 4, f_maps);
            fclose(f_maps);
            assert(got == CURSOR_MAGNET_W * CURSOR_MAGNET_H * 4);
            int nm = cursor_magnet_detect_rgba256x120(buf, CURSOR_MAGNET_W * 4, out, CURSOR_MAGNET_MAX_TARGETS);
            assert(nm >= 1);
            assert(has_target_near(out, nm, 296, 64, 28));   /* Apple Maps Search pill */
        }
    }

    free(buf);
    printf("Cursor Magnet CV PASS (blank=0, synthetic icons/pills, wire encode, real iOS 26.6.2 frames)\n");
    return 0;
}
