# MMI touch cursor for MU1316 (v2 — Apple Trackpad feel)

This wired build targets `MHI2Q_US_AUG22_P5087_MU1316` with the 1024 × 480 central display (`188 × 88 mm`) and the Audi B9 circular MMI Navigation Plus touchwheel (`8W0 919 614`, 44 mm active surface, 1024 × 1024 logical units, 23.27 units/mm). Build and verify both components with:

```sh
bash scripts/build_java.sh --touch-cursor
QNX_TOOLCHAIN_VARIANT=8.5 bash scripts/build_hook.sh --touch-cursor
bash scripts/test_touch_cursor.sh
```

Both outputs land in `build/touch-cursor/`. The default build remains on the existing pad-to-focus controller (`TouchpadController`).

### Input & ergonomics (`PadGestures` + `CursorPad`)

- **Wake-only capacitive tap:** Touching down or tapping the capacitive pad wakes and displays the cursor at its current position with **zero movement** and **zero click**. A 12-unit (~0.52 mm) Euclidean touch-down deadzone prevents finger-landing jitter from drifting the cursor before deliberate motion begins.
- **Physical knob push (`Key.DDS_SELECT`) = click & click-and-drag:** When the cursor is visible, pressing the physical rotary knob consumes `DDS_SELECT` and emits a single-contact touch-down at the magnetized `(x, y)`. Moving a finger while holding the knob drags smoothly (scrubbing sliders, panning, reordering). Releasing the knob emits touch-up. When the cursor is hidden, `DDS_SELECT` passes straight through to stock CarPlay focus-select.
- **Instant rotary takeover:** Turning the rotary knob (`updateRotary(i != 0)`) or pressing any non-`DDS_SELECT` hard key immediately hides the cursor on the same tick and cancels any active touch/drag.
- **Audi B9 44 mm Apple Trackpad ballistics:** Smooth cubic-Hermite S-curve acceleration (`0.55×` ≈ 12.8 px/mm at slow aiming speeds `<= 200 u/s` up to `2.65×` ≈ 61.7 px/mm on fast flicks `>= 2200 u/s`, so a 18 mm flick crosses 1024 px in one sweep), sub-pixel accumulators, and a velocity-adaptive 1-Euro low-pass filter (jitter-free on bumps, zero lag on fast swipes). Idle fade timeout matches Audi's own `FingerTraceController` (`2500 ms`, fade starting at `2100 ms`).
- **2-finger Pan vs Pinch-to-Zoom separation:** Virtual span starts at `R0 = 80 px` (160 px total) and stays locked during pan while separation change stays within `26` pad units (~1.1 mm) hysteresis (zero accidental zoom while panning maps/lists). Crossing hysteresis transitions smoothly into nonlinear pinch (`R = clamp(80 * (d / dRef)^1.35, 22, 215)`). Virtual center clamping preserves full span near screen edges so panning near the top/bottom/sides never collapses fingers into a false zoom.

### Native C QNX Screen 60 Hz overlay (`hook/touch_cursor/cursor_overlay.c`)

- Eliminates Java/EAL Kanzi scene-graph redraw latency (`fireRenderEvent()` on interpreted J9 `-Xint`) by hosting a `224 × 144` premultiplied `RGBA8888` C2D-composited window on Display 4 (`zorder = 90`, `SCREEN_TRANSPARENCY_SOURCE_OVER`).
- `libscreen.so.1` is resolved via `dlopen()` so `libcarplay_hook.so` keeps zero hard `DT_NEEDED` dependency on Screen. If Screen is unavailable, `EVT_CURSOR_READY (0x0043)` publishes `0` and `CursorPad` falls back automatically to `CarPlayCursorRing` (EAL).
- Java sends 10-byte binary `CMD_CURSOR_STATE (0x011D)` frames (`flags, x, y, alpha, morph_w, morph_h`).
- **Hollow circular Siri ring animations (ARMv7 NEON):**
  - **Idle:** crisp hollow pure-white ring (`R = 20 px`, zero UI occlusion in center, `~29 µs/frame` host `-O2`, `0% CPU` asleep on `pthread_cond_wait`).
  - **Wake-up (`hidden -> visible`) & Knob Press (`DDS_SELECT`):** full 3-lobe circular Siri wave (Cobalt Blue, Rose Pink, Emerald Mint with additive cyan/violet/yellow/white intersections) traveling seamlessly around the ring (`~380 ms` on wake, contracted `R = 16 px` burst on click).
  - **Steady glide:** ONE calm, sculpted single-color Siri wave on the leading arc of the ring along the pull vector (`~110 µs/frame` host `-O2`, zero noisy ripples).
  - **Vector turn:** changing direction (>35°) smoothly advances to the next Siri palette color (`Emerald -> Cobalt -> Rose -> Violet`) while a 2nd wave fades out from the old direction (`~128 µs/frame` host `-O2`), then returns to a single calm wave.
  - **ARMv7 NEON optimization:** zero `atan2f`/`sinf`/`cosf`/`expf`/`vdiv.f32` per pixel (Chebyshev harmonics + 4-pixel-wide `float32x4_t` kernel with `vrsqrteq_f32`/`vrsqrtsq_f32` + `vst1q_u32`, `414` NEON `q`-reg instructions verified in `cursor_overlay.o`) — expected APQ8064 Krait load during active 60 Hz glide is **`~0.20–0.35 ms/frame` (`~1.2–2.1%` of 1 core / `< 0.55%` of 4-core SoC)**, dropping to **`0% CPU`** when stopped.
  - Magnetic morph draws a rounded-rect iPadOS highlight, and a 4-second watchdog auto-hides the window if Java goes silent.

### 2-tier iPadOS magnetism (`PadGestures` + `hook/touch_cursor/cursor_magnet.c`)

- **Tier 1 (always ON, 0 ms, zero-allocation):** Precomputed exact iOS 26.6.2 CarPlay Dock coordinates on `1024 × 480` (`cx = 52` LHD / `971` RHD; 3 app icons `cy = 166, 240, 314`; Home button `cy = 427`) with **Directional Breakaway** (moving away from icon center immediately drops pull to 0) and **Auto-Escape** (quick direction reversal suppresses snapping for 1.5 s so the user never fights a rubber band).
- **Tier 2 (`cursor_magnet.c`, OFF by default — opt-in checkbox `"Cursor Snapping"` in MMI CarPlay Settings):**
  - Persisted via `KEY_CURSOR_MAGNET = 1009` (`cursor_magnet=0|1` in `/tmp/carplay_settings`) and toggled live via `CMD_CURSOR_MAGNET (0x011E)`. When OFF, `libscreen.so.1` readback is never initialized (**0% CPU, 0 RAM**).
  - When enabled and cursor is visible, captures Display 4 downscaled to `128 × 60` (`30 KB`, L1-cache resident) via `screen_read_display()` at `<= 4 Hz`.
  - **Static early-exit:** 64-sample FNV-1a fingerprint skips CV completely (`~0.2 µs`) whenever the screen is unchanged.
  - **ARMv7 NEON SIMD forward-difference gradient** (`vld4.8` / `vabd.u8` / `vmax.u8` / `vqadd.u8` / `vst1.8`, 3 loads per 8 pixels) + generation-stamped `vis_gen` (zero `memset`, zero `malloc`) runs in **`~36–85 µs` (`0.04–0.085 ms`)** per changed frame.
  - **Map-safe & zero-fight filtering:** Strict 4-sided border check (`>= 62%`), exterior halo cleanliness (`<= 42%`), HUD-perimeter-only gate on maps/photos/video, 2-frame temporal stability, strictly inside-only capture (no exterior bleed), gentle `0.28` pull + Directional Breakaway + Auto-Escape.

### Validation

- `bash scripts/test_touch_cursor.sh` verifies Java 1.4 compilation, `PadGesturesTest` (wake-only tap, deadzone, ballistics, knob click/drag, pan/pinch, edge-safe clamping, LHD/RHD dock & CV magnetism, 30,000-sample fuzz), `TouchpadControllerTest`, `CursorClickTest`, `cursor_pinch_test.c`, `cursor_overlay_test.c`, `cursor_magnet_test.c` (including real iOS 26.6.2 Home + Maps frames under ASan/UBSan), and `JavaStockLinkageAudit` (`0 errors` against `MU1316-final.jar` & `MU1316-combined.jar`).
- Interactive workbench: `./lab.sh live` includes a circular **Audi B9 44 mm Touchwheel** simulator (`B9TouchpadModel` + `B9TouchwheelWidget` in `tests/carplay_lab/mhi2q/live_viewer.py`) driving live `labctl` touch & knob HID over the MHI2Q emulator.
