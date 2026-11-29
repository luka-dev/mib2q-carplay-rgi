# Cluster Loader

*The CarPlay cluster waiting animation: PRISM, a glass Apple lit by moving spectral light, drawn by `altscreen_render` until the first decoded picture arrives.*

---

## 🎯 What it is

Before the first decoded video frame arrives, the cluster needs something on screen. The production loader is **PRISM**, a GLES2 fragment shader that draws a glass Apple silhouette whose light moves inside the material, plus the `@LuKa_dev` signature (`altscreen_render/loader/prism.frag:1-2`, `tools/loader_preview/PRISM.md:1-9`). The first decoded picture stops and joins the loader thread, then a 700 ms camera flight reveals live video through the Apple. Steady video returns to the original direct draw. The optimized flight and its tests are described in [PRISM](../../tools/loader_preview/PRISM.md). **[code]**

It replaced the earlier Apple-boot loader (white logo, 12-segment HIG spinner, SF Pro signature, art baked into `common/loader_assets.h`). That shader loader was deployed and seen live at 30 fps with a clean `VIDEO_ON` takeover **[car]**. Its files no longer exist in the tree: there is no `common/loader_assets.h` and no `common/carplay_loader.*`. See `memory/loader_shader_altscreen_port.md` for the history.

## 📚 The look

- An opaque black window. Only two rectangles are drawn: the logo and the signature. No shader runs over the rest of the panel (`altscreen_render/loader/prism_waiting.h:5-7`).
- A glass Apple silhouette of constant size. Only its glass and lighting develop over time (`prism.frag:54`).
- Curved light volumes and soft internal caustics, with no external streak, orb or separate spinner (`prism.frag:1-2`, `:24-37`).
- Launching `altscreen_render` with `DISABLE_SIGNATURE=1` hides the signature and centers the Apple. The launcher leaves the variable unset by default.
- The default `@LuKa_dev` signature in SF Rounded Medium, 122×18 panel pixels (`altscreen_render/loader/prism_baked.h:9104-9105`, `PRISM.md:4-5`).

The artwork stays inside the selected VC safe area. The geometry comes from `altscreen_render/loader/loader_layout.h:30-42`: **[code]**

| View | View rectangle (px) | Content rectangle after padding (px) |
|---|---|---|
| Full, either style | `270, 90, 900, 362` | `270, 90, 900, 304` |
| Compact, Sport | `90, 135, 360, 317` | `90, 135, 360, 252` |
| Compact, Classic | `540, 135, 360, 317` | `540, 135, 360, 252` |

The view comes from the live view-area mode and the style from the VC layout style (`screen_egl_present.c:745-749`).

## ⚙️ Implementation

```mermaid
flowchart TB
  accTitle: PRISM loader render and takeover
  accDescr: Embedded PNG art is decoded once, per-frame uniforms and layout feed the PRISM shader at thirty fps, and the first decoded video frame joins the loader and takes over.
  assets["embedded PNGs in prism_baked.h"]
  decode["stb PNG decode to textures"]
  uniforms["per-frame uniforms and layout"]
  shader["PRISM_WAITING_GLES program"]
  draw["two-rect draw at 30 fps"]
  takeover["first decoded frame joins loader"]
  assets --> decode
  decode --> shader
  uniforms --> shader
  shader --> draw
  draw --> takeover
  classDef primary fill:#dbeafe,stroke:#2563eb,stroke-width:2px,color:#1e3a5f
  classDef success fill:#dcfce7,stroke:#16a34a,stroke-width:2px,color:#14532d
  classDef neutral fill:#f3f4f6,stroke:#6b7280,stroke-width:2px,color:#1f2937
  class assets,decode,uniforms neutral
  class shader,draw primary
  class takeover success
```

| Element | Detail |
|---|---|
| Shader | `PRISM_WAITING_GLES` in the generated `altscreen_render/loader/prism_baked.h:9339`. Its source is `altscreen_render/loader/prism.frag`. It is compiled as `loader_program` (`screen_egl_present.c:247-288`). |
| Uniforms | `iRes`, `iTime`, `uContent`, `uSigRect`, `uMaterial`, `uSig`, set each frame in `ep_loader_frame` (`screen_egl_present.c:738-784`). |
| Art | Two PNGs embedded in `prism_baked.h`: a 512×512 material and the signature. They are decoded from memory by a PNG-only `stb_image` (`STBI_NO_THREAD_LOCALS`, `altscreen_render/loader/prism.c:1-18`). There is no file IO at boot. |
| Timing | The loader starts with a visible contour and partial fill at `t = 1.05 s` (`PRISM_START_MS`). It runs at a 33.3 ms period, and at 66.7 ms while a stream is pending decode (`altscreen_render/pipeline_timing.h:6-9`, `screen_egl_present.c:830-832`). |
| Stop | The stop request does not take `gl_lock`. If the join times out in an EGL/Adreno wedge, the renderer exits safely instead of freeing live images (`screen_egl_present.c:878-914`, `ALT_LOADER_STOP_WAIT_MS = 750`). |
| Build | `altscreen_render/Makefile` builds `loader/prism.c` into the QNX sink and depends on the four loader headers. |

## 🔧 Host preview and tuning

`tools/loader_preview/` holds `prism_preview.c`, the macOS preview, which uses the same loader implementation. Controls are **R** replay, **V** full/compact, **S** Sport/Classic, **G** guides, **Space** pause, and **Esc** close. Stills are captured with `--time`, `--capture`, `--frames`, `--view` and `--style`. `make bake` regenerates `prism_baked.h` from the material and signature generators (`bake_prism.py`, `prepare_material.py`, `prepare_signature.py`), which needs Python, Pillow, NumPy, SciPy and the local macOS font (`tools/loader_preview/PRISM.md:32-58`). **[code]**

## 🔄 Waiting and flight lifecycle

The waiting shader and short flight shader have separate lifetimes. Current behavior: **[code]**

- One existing managed RGBA plane 99 at 1440×542; no new plane, process, Java context or shell monitor.
- A 30 Hz thread draws PRISM only while waiting. The shader has no video sampler, no zoom and no refraction of video.
- Each waiting frame clears to opaque black and draws the logo and signature rectangles in one batch. Shader coverage is **3.42 %** of the panel in the full layout and **2.34 %** in compact with the signature enabled; these are areas, not a measured GPU speed-up.
- The first decoded picture joins the waiting thread and caches only the Apple and signature once in a 256×256 crop at native pixel density. A 700 ms single-pass shader combines this cache, the logo mask and the current native video image. Then subsequent video uses the original direct draw, with no extra pass or video copy. A held, client-owned OMX picture lets a static map complete the animation; newer pictures can replace it.
- Decoder teardown joins the video presenter and stops the loader without another draw. The last RGBA swap remains until Java restores the stock map, so disconnect cannot flash PRISM. The next decoder start synchronously posts a fresh PRISM frame. A caught-up or temporarily quiet stream does **not** restart the loader.
- `LOADER_READY` (0x83) confirms a freshly posted waiting frame for the current decode generation; `VIDEO_ON` confirms video. `VIDEO_OFF` invalidates readiness and never starts PRISM. Java gates plane 99 takeover on these explicit readiness events, and clears readiness on lifecycle stop. Native renderer and Java must be updated together. ([Cluster Contexts](../cluster-and-rgi/CLUSTER_CONTEXTS.md)).

- Every status packet echoes the 24-bit `CMD_READINESS` request epoch in bytes 1..3. Module start clears readiness and queues a new epoch before publishing the target context; stop rejects all replies. The epoch check and readiness/video update share the lifecycle lock. A new control peer invalidates the old state and receives the current request. The native loop samples state after receiving a request, including when a surviving stream stays ON. No extra waiting timer or packet size change is required.

The video path around it keeps per-picture external-image rebinding, `glFinish` before buffer recycling, the 750 ms stop watchdog, the 1000 ms input deadline (`ALT_INPUT_WAIT_MS`, `pipeline_timing.h:8`), receipt-time diagnostics and no output-age dropping ([AltScreen Frame Rate](ALTSCREEN_FRAME_RATE.md)).

Cold boot on 2026-09-16 still showed about 1.5 s of black: `Screen/EGL open` took **1349 ms** and the first OMX start **755 ms**, and Java had selected ctx 81 before the renderer connected. The renderer-ready wait removes the empty-plane selection without adding a minimum loader duration; the visible duration after the next reboot is **[open]**. **[car]**

Sources: `ALTSCREEN_PRISM_WAITING_2026_09_14`, `ALTSCREEN_VC_NAV_STATUSBAR`

Surface readiness is separate from [stock Navigation initialization](../cluster-and-rgi/NAV_INITIALIZING_SCREEN.md).
The renderer-ready wait avoids selecting an empty CarPlay plane; it does not
clear the stock NAVSD INITIALIZING screen. The earlier NAVSD workaround was
removed after the owner's cold-boot test.

## ⏱️ Renderer start cost

Both renderers start only when the first `dio_manager` generation after boot starts `carplay_monitor.sh`; later sessions adopt the running processes, so this cost is paid once per boot.

| Step | Cost | Change (2026-09-24) |
|---|---|---|
| `altscreen_render` Screen/EGL open (EGL init, YUV + PRISM shader compile, two PNG decodes, first PRISM frame) | **1349 ms** on the car (2026-09-16) **[car]** | program-binary cache, below |
| PRISM PNG decodes (512×512 material + signature, stb_image) | 2.4 ms on the Mac host; roughly tens of ms on Krait (estimate) | none, too small |
| `maneuver_render`: five programs (main, flat, shadow, cutout, FXAA) | not measured | program-binary cache |
| Control link to Java (`:19832`) and route socket (`:19800`) retry while Java is not listening | up to 1 s each | retry every 200 ms |
| `carplay_monitor.sh` `sleep 1` before the first renderer and between the two | 2 s | removed: the renderers never gate dio, and SI's 10 s budget ends at the phone's control SETUP (USB/NCM/mDNS-bound). Watch `[CSIStateRunning]` for `TIMEOUT_STARTUP` on cold boots. |

**Program-binary cache** (`common/gl_program_cache.h`). There is no offline compiler for the Adreno 320 driver (stock Kanzi ships binaries from Harman's toolchain, which we do not have), so the cache fills on the unit. The driver (`/proc/boot/OpenGLES20.so`) advertises `GL_OES_get_program_binary` and `GL_AMD_program_binary_Z400`. After the first successful link each program's binary is saved to `/mnt/persist/var/app/luka_carplay_altscreen/<key>.bin` or `.../luka_carplay_maneuver/<key>.bin` (qnx6 `rw` in `/etc/fstab`, survives power-off); later launches call `glProgramBinaryOES` instead of compiling. The key hashes the tag (attribute bindings), both sources, `GL_RENDERER` and `GL_VERSION`, so a shader edit or a firmware driver update misses. A missing extension, a corrupt or rejected binary, or a failed link deletes the file and falls back to compiling. Uninstall removes both directories. Test: `tests/gl_program_cache_test.c`. The saving on the car is **[open]**: compare the next two cold boots' `Screen/EGL open took` lines (the first fills the cache, the second hits it).

**Timestamps.** Renderer milestones (process start, listening, control link up, `VIDEO_ON/OFF`, hook connected; `maneuver_render` start, EGL, route socket) and every Java log line now carry the hook's `HH:MM:SS.mmm` wall clock (`common/log_stamp.h`, `Log.java`), so one cold boot gives a cross-process startup timeline. QEMU cannot give these numbers: the harness has no Screen, OMX or Adreno and runs single-core TCG.

## ❌ The PRISM compositor that was removed

The intermediate design (commit `7fce1c4`) kept a compositor thread alive for a smooth, reversible PRISM↔video handoff. Each OMX callback submitted to `prism_queue` and waited for the compositor to copy the native source into an owned RGBA FBO, run PRISM and swap before `prism_queue_complete` released the callback: an extra rendezvous and a full-frame GPU pass per picture, tying OMX buffer recycling to compositor speed. Once the handoff reached 1 the shader had a cheap passthrough branch, but the cache copy and rendezvous stayed. **[code]** (historical)

On the car (2026-09-14) the user saw about **30 s of black**, repeated PRISM/video transitions and badly delayed pictures. `build/hu-log-review-20260914/altscreen_render.log` showed three input-buffer timeouts followed by transport reconnects and decoder generations 1–4, plus two renderer restarts; later logs reached 1800 posted pictures at about 64 ms interarrival and 2 ms average swap, which proves activity, not freshness. The old queue held up to 1024 compressed records / 24 MiB with no receipt timestamp. A follow-up candidate paced the compositor outside `gl_lock` on a 33.33 ms budget, raised the input deadline from 500 ms to a shared 1000 ms, carried socket receipt time through OMX `nTimeStamp`, and skipped decoded pictures older than 200 ms when a newer one had entered OMX. That age filter later proved harmful and was removed ([AltScreen Frame Rate](ALTSCREEN_FRAME_RATE.md)). Both HU addresses stopped answering SSH during this work. **[car]**

The user then cancelled the two-layer approach and asked for the old simple loader with immediate video takeover. Superseded candidates that must **not** be deployed: `altscreen-prism-waiting-20260914`, `altscreen-classic-loader-20260914` (the intermediate classic Apple + spinner build), `altscreen-latency-20260914`. The retained candidate was `build/releases/altscreen-prism-cleanup-20260914/`.

Sources: `ALTSCREEN_LATENCY_AUDIT_2026_09_14`, `ALTSCREEN_PRISM_WAITING_2026_09_14`

## 🏠 No main-screen startup loader

The HU cursor and main-screen startup overlay experiment was removed on 2026-09-14. Stock `libairplay.so` owns main stream 110 and displayable 59; HU context 78 is again `{16, 59}`; the hook does not interpose main-video config/render or publish an extra HU readiness protocol, and stock `TMDeviceControl` owns the Smartphone Integration identity and selected menu item. The MMI touchpad now drives CarPlay's native trackpad focus mode (the DPAD `TouchpadController` was removed on 2026-09-23; see [Architecture](../reference/ARCHITECTURE.md#mmi-touchpad)); touchscreen and console selection/rotation use stock DSI paths; there is no pointer plane, pointer transport or synthetic click. The supervisor starts only `maneuver_render` and `altscreen_render`; the card installer removes the old HU renderer executable on upgrade. That removal was verified locally, not on a physical HU at the time. **[code]**

Sources: `CARPLAY_STARTUP_LOADER_PLAN`

## ✅ Status

Offline checks: `make -C tools/loader_preview check check-bake` and `make -C altscreen_render hostcheck` (syntax-only against stub headers, `altscreen_render/Makefile:60-67`). The Docker ARM build via `scripts/build_renderers.sh` asserts `emutls = 0` (`scripts/build_renderers.sh:95-100`). **[code]**

Before the old shader was deleted, the production waiting artwork matched the original PRISM at stream-mix zero within **1/255 per channel** across four VC layouts and six phases. `test_prism_waiting.c` compares full-panel and bounded draws, the eight artwork uniforms, black safe-area margins and opaque output. `altscreen_present_test.c` runs the real presenter against GL/Screen stubs: loader stop/join before video, no waiting redraw after the first frame, one draw per picture, external-image refresh, GPU completion before post, swap-failure reporting and reconnect, under ASan/UBSan. The ARM build is only a link/ABI check; Adreno 320 timing needs the car.

`PRISM.md` itself says that Adreno performance, Screen pacing and reconnect behaviour still need HU testing (`tools/loader_preview/PRISM.md:69`). The on-unit look and pacing of PRISM are therefore **[open]**. See `memory/graphics_root_egl_trap.md`, `memory/qnx_tls_emutls_trap.md`, and [Video Pipeline](VIDEO_PIPELINE.md) for the delivery path the loader hands over to.

---

## 📌 Related

`altscreen_render` is a persistent renderer. `carplay_monitor.sh` starts or adopts it, restarts it only when it is missing, and leaves it alive across ordinary `dio_manager` exits. Java never spawns or kills it (`deploy/smartphone_integrator/README.md:72-89`). See [Reconnect and Lifecycle](RECONNECT_AND_LIFECYCLE.md) and [AltScreen and Video overview](README.md); for the HMI start order that decides what appears first see [HMI Startup and Identity](../connect-and-usb/HMI_STARTUP_AND_IDENTITY.md), and for the renderer log audit [Production Audits](../build-and-deploy/archive/PRODUCTION_AUDITS.md).

## 📚 Sources

Merged originals were removed from the tree after this note absorbed them; they remain in git history (commit 23972aa).

- `ALTSCREEN_PRISM_WAITING_2026_09_14` — the final waiting-only PRISM design and its tests.
- `ALTSCREEN_LATENCY_AUDIT_2026_09_14` — the removed compositor, the 30 s black report, superseded candidates.
- `CARPLAY_STARTUP_LOADER_PLAN` — removal of the HU main-screen overlay and cursor.
- `ALTSCREEN_VC_NAV_STATUSBAR` — renderer-ready ordering and cold-boot timings.
- `tools/loader_preview/PRISM.md`, `memory/loader_shader_altscreen_port.md`.
