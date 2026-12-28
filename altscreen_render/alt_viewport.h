/*
 * Which part of a decoded cluster stream is the picture.
 *
 * CarPlay sends a stream that is all picture. Android Auto only encodes the
 * standard 16:9 sizes: the head unit asks for margins, the phone splits them
 * evenly and draws its cluster UI in the centre. No CarPlay cluster stream is
 * 16:9, so the decoded size is enough to tell the two apart.
 *
 *   1920x1080, margins 480x540 -> centred 1440x540
 *   1280x720,  margins   0x240 -> centred 1280x480
 *
 * Viewport sizes from kamgurgul/mib2q-carplay (aa_hook, altscreen_render).
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef ALT_VIEWPORT_H
#define ALT_VIEWPORT_H

typedef struct {
    int width, height;          /* picture size in stream pixels */
    float u0, v0, u1, v1;       /* picture in texture coordinates, origin top-left */
    int cropped;
} alt_viewport_t;

static inline alt_viewport_t alt_viewport(int src_w, int src_h, int out_w, int out_h) {
    alt_viewport_t v = { src_w, src_h, 0.0f, 0.0f, 1.0f, 1.0f, 0 };
    int dw, dh;
    if (src_w == 1920 && src_h == 1080)     { v.width = 1440; v.height = 540; }
    else if (src_w == 1280 && src_h == 720) { v.width = 1280; v.height = 480; }
    else return v;
    /* The cluster plane is 542 lines high. One more margin line on each side
     * keeps one stream pixel per screen pixel; stretching by 2 lines blurs text. */
    dw = out_w - v.width;
    dh = out_h - v.height;
    if (dw >= -2 && dw <= 2 && dh >= -2 && dh <= 2) { v.width = out_w; v.height = out_h; }
    v.u0 = (float)(src_w - v.width) / 2.0f / (float)src_w;
    v.v0 = (float)(src_h - v.height) / 2.0f / (float)src_h;
    v.u1 = 1.0f - v.u0;
    v.v1 = 1.0f - v.v0;
    v.cropped = 1;
    return v;
}

#endif /* ALT_VIEWPORT_H */
