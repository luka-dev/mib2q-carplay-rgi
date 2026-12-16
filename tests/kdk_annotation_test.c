/*
 * Verify the KDK video-annotation follow-off ECC strip matches Audi's stock
 * guidanceview/annotation_follow_off.bin (100x1 RGB -> RGBA, "KDK-V1|1-0").
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../maneuver_render/kdk_annotation.h"

int main(void) {
    static const uint8_t expected_prefix[30] = {
        0x41, 0x0b, 0x08, 0x00, 0x5f, 0x0d, 0x00, 0x01, 0x00, 0x11,
        0x0a, 0x00, 0x01, 0x4b, 0x51, 0x44, 0x4b, 0x2d, 0x56, 0x05,
        0x31, 0x7c, 0x31, 0x2d, 0x5d, 0x30, 0x00, 0x00, 0x00, 0x41,
    };
    uint8_t rgba[CR_KDK_ANNOT_WIDTH * 4];
    uint8_t rgb[CR_KDK_ANNOT_RGB_BYTES];
    uint8_t decoded[24];
    int i;

    cr_kdk_annotation_fill_rgba(rgba);

    /* Simulate VC kdgui_2dmgr glReadPixels(GL_RGBA) + alpha-byte skip. */
    for (i = 0; i < CR_KDK_ANNOT_WIDTH; i++) {
        assert(rgba[i * 4 + 3] == 0xff);
        rgb[i * 3 + 0] = rgba[i * 4 + 0];
        rgb[i * 3 + 1] = rgba[i * 4 + 1];
        rgb[i * 3 + 2] = rgba[i * 4 + 2];
    }

    assert(memcmp(rgb, expected_prefix, sizeof(expected_prefix)) == 0);
    for (i = 30; i < CR_KDK_ANNOT_RGB_BYTES; i++)
        assert(rgb[i] == 0xcd);

    /* Unpack the 6 x (4 data + 1 ECC parity) blocks and verify payload. */
    for (i = 0; i < 6; i++)
        memcpy(decoded + i * 4, rgb + i * 5, 4);

    assert(decoded[0] == 'A');
    assert(decoded[3] == 0x00); /* follow = 0 */
    assert(decoded[8] == 0x0a && decoded[9] == 0x00); /* payload len = 10 */
    assert(memcmp(decoded + 11, "KDK-V1|1-0", 10) == 0);

    puts("kdk_annotation: 100x1 RGBA packing, alpha=0xff, 300B stream, KDK-V1|1-0 PASS");
    return 0;
}
