/*
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */

#ifndef ALTSCREEN_SCREEN_EGL_PRESENT_H
#define ALTSCREEN_SCREEN_EGL_PRESENT_H

typedef struct screen_egl_present screen_egl_present_t;

/* Create the managed RGBA8888 cluster output immediately, before an RTSP/OMX
 * session exists. The presenter owns a local 30-fps PRISM waiting loader;
 * decoder-native Qualcomm 32m sources are attached later. */
screen_egl_present_t *screen_egl_present_create_output(int width, int height,
                                                       volatile int *view_area_mode,
                                                       volatile int *layout_style);

/* Allocate decoder-native Qualcomm 32m Screen WINDOW buffers sized to the
 * incoming H.264 stream (src_width x src_height) and import them as external
 * EGLImages without replacing the existing RGBA output window (width x height).
 * When src differs from output, presentation automatically uses the single-pass
 * 8-tap RGSS + FidelityFX CAS downsampler shader. */
int screen_egl_present_attach_sources(screen_egl_present_t *p,
                                      unsigned int source_count,
                                      int src_width, int src_height);

/* Loader lifecycle. start is idempotent; stop joins the loader thread and
 * guarantees it no longer draws or posts the output window. */
int  screen_egl_present_start_loader(screen_egl_present_t *p);
void screen_egl_present_stop_loader(screen_egl_present_t *p);
/* Called only by the presentation worker, including static-frame timer ticks. */
int screen_egl_present_transition_active(screen_egl_present_t *p);
/* During OMX startup/first-IDR wait, reduce only PRISM draw cadence to 15 Hz.
 * Direct decoded-video presentation never uses this budget. */
void screen_egl_present_set_stream_pending(screen_egl_present_t *p, int pending);
/* Remaining milliseconds in the minimum PRISM loader display window (0 when
 * expired or inactive). Used by the presenter queue to hold the newest decoded
 * frame without starving OMX buffers or losing a static initial map frame. */
long screen_egl_present_loader_hold_remaining_ms(screen_egl_present_t *p);

void *screen_egl_present_source_pointer(screen_egl_present_t *p,
                                        unsigned int index);
unsigned int screen_egl_present_source_capacity(screen_egl_present_t *p,
                                                 unsigned int index);

/* Stop/join the waiting loader and present decoded 32m buffers through the
 * Adreno external-image sampler into the RGBA cluster window. The optional
 * 700 ms flight samples live video before switching to the direct draw.
 * The call completes GPU reads before returning, so
 * the presentation worker may safely recycle that exact OMX output buffer.
 * Never call from the decoder callback; queue its source index to the worker. */
int screen_egl_present_frame(screen_egl_present_t *p,
                             unsigned int source_index,
                             unsigned int filled_len);
/* Called after the presentation worker has stopped, before the next session. */
void screen_egl_present_reset_timing(screen_egl_present_t *p);

/* Recreate only the managed RGBA8888 plane-99 window and its EGLSurface.
 * Decoder-native WINDOW buffers, pixmap aliases, EGLImages, textures and OMX
 * pointers remain intact.  Must be called by the server thread, never from an
 * OMX callback. */
int screen_egl_present_recover_output(screen_egl_present_t *p);

void screen_egl_present_destroy(screen_egl_present_t *p);

#endif /* ALTSCREEN_SCREEN_EGL_PRESENT_H */
