/*
 * altscreen_render — video sink interface.
 *
 * The receiver hands each Annex-B payload (in arrival order: SPS/PPS header
 * first, then frames) to the active sink.  Two implementations:
 *   - sink_file.c     : append the raw stream to a .h264 file (Mac/debug; the
 *                       whole hook→renderer wire is provable with ffplay).
 *   - sink_omx_qnx.c  : QNX — OMX AVC decode → GL texture → present on the
 *                       instrument-cluster surface (the real target).
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
#ifndef ALTSCREEN_RENDER_SINK_H
#define ALTSCREEN_RENDER_SINK_H

#include <stdint.h>
#include "../common/alt_video_wire.h"

/* Called once at startup.  Returns 0 on success, <0 on fatal init failure. */
int  av_sink_open(void);

/* One Annex-B payload from the decoder worker. Returns 0 when accepted, <0
 * when decoder continuity was lost. The caller must end this connection so
 * the hook reconnects with config + a fresh IDR, never another delta frame.
 * received_ms is local CLOCK_MONOTONIC at socket receipt, before queue/startup
 * delays. Zero means unavailable; it never changes decoder order. */
int av_sink_frame(const uint8_t *annexb, uint32_t len, uint64_t received_ms);
int av_sink_frame_ex(const uint8_t *annexb, uint32_t len, uint64_t received_ms,
                     const alt_frame_meta_t *meta);

/* True only after the current session has produced and successfully presented
 * at least one decoded frame.  A TCP connection or decoder start is not visual
 * readiness: Java uses this edge to leave the stock cluster context. Called
 * by the control thread; the implementation must synchronize the snapshot
 * with its decode callbacks and suppress readiness during teardown. */
int  av_sink_video_ready(void);
/* A fresh waiting frame was posted for the current session. False at teardown
 * and after video takes over; the control channel also fences decode generations. */
int  av_sink_loader_ready(void);
/* True when a running, ready decoder has stopped producing decoded output
 * while picture frames are actively arriving (soft stage). Keeps Java VIDEO_ON
 * intact while main.c sends STATUS 0 so the hook requests a fresh IDR. Auto-
 * expires once picture input goes idle. */
int  av_sink_output_stalled(void);
/* Atomic locked snapshot of (video_ready, loader_ready, output_stalled) so
 * control-thread health publishing never splits readiness from teardown or
 * soft-stall state. Any output pointer may be NULL. */
void av_sink_present_snapshot(int *video_ready, int *loader_ready, int *output_stalled);

enum { ALT_PRESENT_OFF = 0, ALT_PRESENT_VIDEO = 1, ALT_PRESENT_LOADER = 2 };

/* Select the startup-loader geometry.  style: 0=Sport,
 * 1=Classic, 255=unknown (preserve the current/default Sport geometry).
 * rawSkin is diagnostic only and comes from stock LastmodeStorage. */
void av_sink_set_layout(int mode, int style, int rawSkin);

/* Called when the client disconnects (session end) — flush/reset decoder so the
 * next session starts clean.  The process keeps running to accept the next one. */
void av_sink_session_end(void);

/* Called once before process exit. */
void av_sink_close(void);

/* Wedged-video-core exit path, shared by the sink and main.c's watchdogs
 * (88/90/93).  One-shot guarded: the first caller writes the death marker
 * (deaths/backoff, /tmp — RAM, reset by the reboot that fixes the core),
 * captures a bounded sloginfo snapshot, then _exit(exit_code).  Later callers
 * park forever; the first caller's exit is guaranteed (evidence is
 * deadline-bounded).  Never call from a signal handler; never hold sink or
 * queue locks across it.  exit 92 (Screen/EGL startup) deliberately does NOT
 * come through here: it cannot be gated by the marker and must not consume
 * the video-core death budget. */
void av_sink_fatal_exit(int exit_code, const char *reason);

/* Current teardown-helper stage ("idle_stop"/"loaded_release"/"free_buffers"/
 * "free_handle"/"deinit") or NULL when no teardown is in flight.  Watchdogs
 * append it to their reason ("worker_stuck:free_handle"). */
const char *av_sink_omx_stage(void);

#endif /* ALTSCREEN_RENDER_SINK_H */
