/*
 * KDK video-annotation ECC payload ("KDK-V1|1-0", Follow = 0).
 *
 * Stock DisplayManager blits row y=180 (x=0..99, 100x1 px) from the 328x181
 * KDK displayable onto LVDS2 (1000, 540).  On Audi Virtual Cockpit (gtf2),
 * kdgui_2dmgr reads that 100x1 strip via glReadPixels(GL_RGBA) and skips
 * every 4th (alpha) byte, yielding a 300-byte stream (5-byte ECC blocks:
 * 4 data bytes + 1 parity byte).
 *
 * Without KDK-V1|1-0, a latched LVDS_KDK_follow=1 (e.g. from stock Audi Nav)
 * triggers the VC Sport-Mode small-display followStreet overlay (t_KDK_status=0,
 * t_follow_fade=1), hiding our maneuver_render behind Audi's static straight
 * cyan arrow.  Always stamping annotation_follow_off keeps LVDS_KDK_follow=0.
 *
 * Byte-exact copy of stock guidanceview/annotation_follow_off.bin
 * (SHA-256 7840f165fff3f5cbe01010d6639245bb18ef9bdb2365db8b32b8b089480d21cc):
 * 30 ECC bytes ("KDK-V1|1-0") + 270 x 0xcd padding = 300 RGB bytes = 100 px.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */

#ifndef CR_KDK_ANNOTATION_H
#define CR_KDK_ANNOTATION_H

#include <stdint.h>

#define CR_KDK_ANNOT_WIDTH      100
#define CR_KDK_ANNOT_HEIGHT     1
#define CR_KDK_ANNOT_RGB_BYTES  (CR_KDK_ANNOT_WIDTH * 3)
#define CR_KDK_ANNOT_PAD_BYTE   0xcd

static const uint8_t cr_kdk_annot_follow_off_prefix[30] = {
    0x41, 0x0b, 0x08, 0x00, 0x5f, 0x0d, 0x00, 0x01, 0x00, 0x11,
    0x0a, 0x00, 0x01, 0x4b, 0x51, 0x44, 0x4b, 0x2d, 0x56, 0x05,
    0x31, 0x7c, 0x31, 0x2d, 0x5d, 0x30, 0x00, 0x00, 0x00, 0x41,
};

static inline void cr_kdk_annotation_fill_rgba(uint8_t out_rgba[CR_KDK_ANNOT_WIDTH * 4]) {
    int i;
    for (i = 0; i < CR_KDK_ANNOT_WIDTH; i++) {
        int b0 = i * 3;
        out_rgba[i * 4 + 0] = (b0 + 0 < 30) ? cr_kdk_annot_follow_off_prefix[b0 + 0] : CR_KDK_ANNOT_PAD_BYTE;
        out_rgba[i * 4 + 1] = (b0 + 1 < 30) ? cr_kdk_annot_follow_off_prefix[b0 + 1] : CR_KDK_ANNOT_PAD_BYTE;
        out_rgba[i * 4 + 2] = (b0 + 2 < 30) ? cr_kdk_annot_follow_off_prefix[b0 + 2] : CR_KDK_ANNOT_PAD_BYTE;
        out_rgba[i * 4 + 3] = 0xff;
    }
}

#endif /* CR_KDK_ANNOTATION_H */
