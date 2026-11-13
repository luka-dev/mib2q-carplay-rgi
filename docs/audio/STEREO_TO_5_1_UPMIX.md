# Stereo to 5.1 Upmix

The stereo renderer is **SCENE**, with the fine mask net c. It supplies six-channel media for supported external amplifiers and is controlled live from MMI.

## 🧭 Audio paths

| Input | Processing | Output |
| --- | --- | --- |
| Buffered type 103, stereo AAC or supported decoded stereo | SCENE, controlled by the MMI UpMix setting | Six-channel PCM; Off keeps L/R only |
| Buffered type 103, APAC 5.1 with Spatial Audio enabled | Reorder decoded channels; bypass stereo synthesis | Discrete `L R C LFE Ls Rs` |
| APAC 5.1 with the live Spatial Audio setting disabled | Fold to stereo, then follow the UpMix setting | Stereo or synthesized six-channel PCM |
| Realtime type 100, media stereo | Separate SCENE instance, subject to media ownership and deadline guards | Six-channel PCM or L/R fallback |
| Calls, Siri and announcements | Dedicated voice/announcement routes | No music upmix |
| Internal amplifier | Installer disables the six-channel path | Stock stereo |

The type-103 offer is `[65,23]`: APAC 5.1 and AAC-LC stereo. The inline magic cookie selects the decoder; decoded geometry selects processing. Index 66 / 5.1.2 remains experimental and is not enabled by the standard startup configuration. See [Discrete 5.1 Routing](DISCRETE_5_1_ROUTING.md) and [Buffered Audio Path](BUFFERED_AUDIO_PATH.md).

```mermaid
flowchart LR
  accTitle: Current CarPlay audio processing
  accDescr: Buffered audio is decoded and either reordered from discrete 5.1 or synthesized from stereo. Realtime media has a separate scene instance. Music goes to the external amplifier while voice retains its dedicated routes.
  buffered[Buffered type 103] --> decode[Decode by inline cookie]
  decode --> discrete[Discrete 5.1 reorder]
  decode --> scene[SCENE stereo renderer]
  realtime[Realtime media type 100] --> guarded[SCENE with ownership and deadline guards]
  discrete --> gain[Buffered SoundCheck]
  scene --> gain
  gain --> amp[PCM6 to external amplifier]
  guarded --> amp
  voice[Calls and announcements] --> route[Dedicated voice routes]
```

## 🎛️ Live MMI controls

<a id="mmi-level"></a>

**CarPlay UpMix** has three values: **Off, Normal, Intense**. Java persists the selection and sends `CMD_UPMIX` (`0x0119`) to the hook. **Spatial Audio** uses `CMD_SPATIAL` (`0x011A`). These are separate settings: disabling discrete spatial playback does not by itself disable stereo upmix.

`hook/audio/upmix_level.c` reloads `/tmp/carplay_settings` at initialization and session/stream boundaries. Level changes are applied by the audio render paths; they do not directly mutate a worker's engine from the bus thread. Once the Off fade finishes, the renderer skips scene and mask computation and preserves its dry-path latency, with output `L,R,0,0,0,0`.

The persisted fields and command payloads are documented in [Hook to Java Bus](../reference/HOOK_TO_JAVA_BUS.md). The owner's menu route is in the [README settings](../../README.md#mmi-settings).

## 🔊 What SCENE renders

The engine uses a 1024-sample STFT with a 256-sample hop. It separates coherent off-centre places from diffuse content, transfers eligible content to the rear and keeps protected content in front. The mask net supplies vocals, drum core, bass and other posteriors every 512 frames. It runs on a dedicated worker; a missing or invalid blob leaves the spatial engine available without semantic masking.

| Stage | Current behavior |
| --- | --- |
| Front L/R | Retain the input minus transferred content, with the calibrated front anchor |
| Rear Ls/Rs | Transferred places (full band) and decorrelated side content (the side layer alone is low-passed at 7 kHz); no added rear delay |
| Center | The centred lead vocal: the part of the front that the mask net calls lead vocal, that is centred and above ~200 Hz moves from L/R to C with its power kept (silent without the mask net); discrete APAC center is preserved |
| LFE | Assist to the amplifier's own L/R sub feed: a 65 Hz LR4 low-pass run on the input 350 frames ahead of the front (inside the scene latency), so it stays within 7° of the front from 30 to 80 Hz; a 72 Hz front-woofer relief of −2.9 dB; bass/drum mask steering and paired front headroom |
| Rear dynamics | One gain on Ls/Rs from the input envelope, read 3 ms ahead of the output: a swell of up to ±2 dB that follows the track's 3 s energy against its 30 s energy (half the level change, restarted on a track change); on Normal the rear held back by up to 1.9 dB while an onset lasts (10–40 ms), so the front arrives first; up to +2.5 dB while the input decays, for the reverberation between phrases. The LFE gets up to +3 dB on a low transient that the mask net calls drums. The depth follows the UpMix level: Intense runs the swell, tail and LFE figures above and no onset hold (the rear keeps its own attacks), Normal half of the swell, tail and LFE figures, and it glides with a level change; `scene_dynamics` (0–1, default 1) scales both, 0 is the static scene |
| Cabin guard | Bounds the synthesized S16 output using the J525 matrix model: it reduces the LFE first, then Ls/Rs alone by half of what they would need, and the whole frame for the rest; reductions are held and released over ~150 ms |
| Mask-net level | The net's two log-power features are scaled to a running input peak of 1.0 (10 s hold, at most +24 dB), so the scene does not depend on how loud the master is |

The fixed runtime calibration includes `alpha=0.7`, `inst_alpha=0.9`, `inst_gamma=1`, `inst_gamma_lo=1.5` below 700 Hz, `duck_depth=0.25`, `sigma_min=0.08`, `bleed_cancel=0.15` and `wide_pair_alpha=0.35`. The front anchor is 1.5 dB for Normal and 4.5 dB for Intense; LFE gain is 11585 in Q15. These are **compiled parameters**, not environment settings. See `spa_stereo_upmix_config_set_vehicle_scene()` and `spa_upmix_apply_level()` in [stereo_upmix.c](../../hook/audio/stereo_upmix.c). An offline render with `scene_render_hook` plays this calibration and the LFE assist only with `--vehicle on`; without it the tool runs the bare algorithm.

<a id="front-anchor"></a>
<a id="-the-shipped-calibration"></a>

### Calibration reference

The values above are the compiled runtime calibration. The [scene algorithm](UPMIX_SCENE_ALGORITHM_2026-10-08.md) provides the mathematical derivation; use [audio_hook.c](../../hook/audio/audio_hook.c) and [stereo_upmix.c](../../hook/audio/stereo_upmix.c) for the selected implementation.

## ⚙️ Startup configuration

The standard startup exports:

```sh
export AUDIO_SPATIAL=1
export AUDIO_SPATIAL_ATMOS=0
export AUDIO_SPATIAL_ATMOS_MODE=downmix
export AUDIO_SCENE_MASK_BLOB="$H/scene_masknet_c.bin"
export AUDIO_SPATIAL_CODEC_LIB="$H/libcarplay_apac.so"
```

The installer gates `AUDIO_SPATIAL` for the detected amplifier. All supported external amplifier families use the six-channel route; **B&O and Bose are confirmed**. An internal amplifier stays on stock stereo. See [amplifier compatibility](ODIS_AMP_MAPPING.md#external-amplifier-support) and the installer functions `read_amp` / `gate_audio` in [custom.sh](../../install_MoreIncredibleBash/mod/custom.sh).

`AUDIO_SCENE_MASK_BLOB` selects the scene engine’s model file. Use MMI for bypass and level; the scene calibration is compiled into the runtime. Diagnostic buffering controls are a separate interface; see [Buffered Audio Path](BUFFERED_AUDIO_PATH.md).

The blob is `SMSKNET1`, 32,544 bytes. [settings.json](../../models/scene-masknet-c/settings.json) and [check_model_settings.py](../../scripts/check_model_settings.py) check its startup export; they do not expose the compiled calibration as user settings. Startup edits and a replaced hook take effect at the next CarPlay child start. Use MMI settings for live level changes.

<a id="output-order"></a>

## 🔊 SoundCheck and output order

The current buffered implementation does this:

```text
decoded S16 → discrete reorder or SCENE (including S16 cabin guard)
            → SoundCheck programme gain → optional limiter → PCM ring
```

**SoundCheck is confirmed working in vehicle use.**

SoundCheck follows synthesis so its gain does not change the mask net's input features. Metadata processing is enabled; RMS fallback and the optional peak limiter are disabled by default. `spa_soundcheck_main_gain()` caps positive gain using the supplied peak/headroom metadata (`-1 - parameters[2]`) before rounding. The S16 cabin guard precedes this programme gain and is not rerun afterward. See the buffered render path in [audio_hook.c](../../hook/audio/audio_hook.c) and [soundcheck.c](../../hook/audio/soundcheck.c).

Realtime media uses its own engine and worker. The [deadline guard](../../hook/audio/rt_upmix_guard.h) allows a 12 ms processing budget, excuses 64 cold periods and disables upmix after four consecutive overruns; a stream gap of at least 500 ms permits rearming. Calls, Siri, alerts and buffered-media ownership prevent realtime music from taking their rail. Voice/announcement gain is separately fixed at +5 dB with a soft knee above −2.5 dBFS; see [Call and Siri Routing](CALL_AND_SIRI_ROUTING.md).

## 🧪 Verification and deployment

Use [Scene Backend Deploy](../build-and-deploy/SCENE_BACKEND_DEPLOY.md) for packaging, log inspection and comparison of MMI settings. Check discrete playback separately from stereo synthesis, then exercise pause/resume, reconnect and calls.

Model provenance is in [manifest.json](../../models/scene-masknet-c/manifest.json). Earlier calibration, listening and deployment records are in the [audio archive](archive/README.md).
