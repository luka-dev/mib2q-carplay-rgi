# Mixable Siri Audio (`siri_mixable`)

*End-to-end Enhanced Siri mixable audio (types `106 AudioAux` and `107 OutOfBandAVVCAudio`) for wired and wireless MHI2Q CarPlay.*

---

## 🎯 Goal and scope

When Siri speaks on stock Audi MHI2Q CarPlay, iOS opens a main speech stream (`type=100`, `audioType=speech` → `ann4_dio_voice`), which takes main audio focus and interrupts music playback ([Call and Siri Routing](../audio/CALL_AND_SIRI_ROUTING.md)).

On iOS, `SupportsMixableSiriAudio` is derived from `/info` `enhancedSiriInfo.enhancedSiriNotMixable = false`, gated behind the control-SETUP `enhancedSiri` feature negotiation ([Enhanced Siri Contract](ENHANCED_SIRI_CONTRACT.md)).

The `siri_mixable` module (`hook/siri/siri_mixable_hook.c`) implements full wired and wireless mixable Siri audio:

1. **Negotiation & `/info` advertisement**:
   - Adds `enhancedSiriInfo` (`enhancedSiriVoice=false`, `enhancedSiriNotMixable=false`, `voiceModelSupportedLanguages=[]`) and `extendedFeatures += "enhancedSiri"`.
   - Merges `type=106` (`AudioAux`, `audioOutputFormats = 0x40`) and `type=107` (`OutOfBandAVVCAudio`, `audioInputFormats = 0x40`) into `/info` `audioFormats` and `audioLatencies` (`80000` µs). Without both `106` and `107` in `/info`, `APCarPlayAudioFormatsCreate` sets `HasCarPlayAudioFormats = 0` and iOS skips **all** CarPlay audio streams (`103`, `100`, `102`, `106`, `107`).
   - Adds `"enhancedSiri"` to control-SETUP `response["enabledFeatures"]` strictly when proposed by the phone, and responds `200 OK` to incoming `'zll '` / `enhancedSiriParameters` HTTP `SET_PARAMETER` requests (capturing up to 64 KiB to `/tmp/siri_zll_last.bin`).
2. **Audio stream bridging (`106` RX & `107` TX)** over both wired (24 kHz Big-Endian PCM) and wireless (Opus + ChaCha20-Poly1305 AEAD).

Voice trigger ("Hey Siri" via the car microphone) remains disabled (`enhancedSiriVoice: false`); on-device "Hey Siri" on the iPhone continues to work, and steering-wheel Siri button triggers `106` + `107`.

---

## ⚙️ Runtime modes (`CARPLAY_SIRI_MIXABLE`)

`CARPLAY_SIRI_MIXABLE` is read by value (never bare presence) and defaults to `"1"` (`NEGOTIATE`, `SIRI_MIXABLE_DEFAULT_ENV`):

| Value | Mode | `/info` mutation | Control SETUP `enabledFeatures` | Stream `106`/`107` + `'zll '` |
|---|---|---|---|---|
| `0`, `off`, `false` | `PROBE` | None | None (logs phone `features` at `WARN`) | None |
| `info` | `INFO_ONLY` | Adds `enhancedSiriInfo`, `extendedFeatures`, `106`/`107` | None | None |
| unset, `1`, `on`, `true`, `yes` *(default)* | `NEGOTIATE` | Adds `enhancedSiriInfo`, `extendedFeatures`, `106`/`107` | Adds `"enhancedSiri"` if proposed | Active (`106`/`107` + `200 OK`) |

---

## 🔌 QSA topology & RTP transport (MHI2Q)

### 1. UDP ports & PF firewall rules
- `siri_open_udp_dual` binds dual-stack `AF_INET` + `AF_INET6` (`IPV6_V6ONLY=1`) UDP sockets from candidate lists:
  - `106 AudioAux`: `{6010, 6020, 7070, 0}`
  - `107 OutOfBandAVVCAudio`: `{6011, 6021, 7071, 0}`
- Ports `6010:6011`, `6020:6021`, and `7070:7071` are permitted in MHI2Q `pf.conf` (and replicated to `uap0` by `pf_reload_wireless.sh`). Preferring `6010`/`6011` avoids `EADDRINUSE` collisions with stock `Main` audio (`type=100`), which binds `7070` during calls/media and otherwise triggers `<DIO_MAIN> Shutdown signaled: 1` if a call is placed after Siri.
- Peer `(IP, dport)` for `107` TX is resolved from the first incoming `106` RTP packet's source IP combined with `dataPort` from `107` `SETUP` (with `recvfrom` fallback on `107`).

### 2. Downlink Siri TTS (`106 AudioAux` → `ann3_dio_ann`)
- **QSA contract (`ann3_dio_ann`)**: `48000 Hz`, mono, `S16_LE`, **strictly block-mode `frag_size=1536` (`frags=1..4`)**.
- Partial writes or unaligned sizes fail/drop in `io-audio`; `siri_aux_rx_thread` accumulates into a `1536`-byte `frag_buf` (zero-padding and flushing on teardown) and pre-fills **2 silent blocks (`3072` bytes)** on open to prevent `deva_trigger` underruns.
- **Wired `0x40` PCM**: iOS sends `PT=106` packets (`360` B payload = `180` samples = `7.5 ms` @ 24 kHz) in **Big-Endian (`BE`)** `S16` PCM (verified live: `diff_be=7603` vs `diff_le=453904`). `siri_aux_rx_thread` auto-detects endianness on the first active frame (`g_aux_is_be` defaults to `1`) and linearly upsamples 2:1 to 48 kHz mono `S16_LE`.

### 3. Uplink Siri microphone (`sse_bundle_1` → Nuance `libsse.so` → `107 OutOfBandAVVCAudio`)
- **Why `mic2_dio` is silent during `107`**: QSA `mic2_dio` (`48000 Hz` mono, `frag_size=1536`) is fed via the `sse` loopback (`Input=24 -> Output=4` on `MS_PH_UL`) driven in userspace by `/mnt/app/eso/bin/apps/sseProc`, which only activates for `MODE_HFP_ON` or `MODE_SDS_*`. During `enhancedSiri` (`107`), `mic2_dio` reads all-zeros.
- **Direct `sse_bundle_1` capture**: `siri_oovc_tx_thread` captures from **`sse_bundle_1`** (`csd_capture_sse`, **`48000 Hz`, 3 ch, `S16_LE`, `frag_size=4608` = 768 frames = 16 ms**, `frags=1..4`). Live cabin measurements showed `ch0` and `ch1` are active microphones (`max_peaks` ~6000–17700) while `ch2` is `0`.
- **Reverse-engineered Nuance `libsse.so` ABI (`/mnt/app/eso/lib/libsse.so`)**:
  ```c
  typedef struct {
    uint16_t num_bsd;
    uint16_t pad;
    const void *blobs[3];
    uint32_t sizes[3];
  } siri_sse_init_cfg_t;

  int sseCreate(void **handle, int arg1, int arg2);              // (0, 0)
  int sseInitialize(void *handle, const siri_sse_init_cfg_t *cfg);
  int sseProcess(void *handle,
                 const int16_t *in_mic[4],   // num_mic at *(uint16_t *)(h + 0x2a)
                 const int16_t *in_ref[4],   // num_ref at *(uint16_t *)(h + 0x160)
                 int16_t *out[4],            // num_out at *(uint16_t *)(h + 0x15c)
                 int16_t *out_proc[4],       // processed speech output (5th arg!)
                 void *unused, void *dbg_io);
  int sseDestroy(void **handle);             // takes void **, not void *
  ```
  - **Opaque handle fields**: `+0x00` magic `0x00e6702f`; `+0x2a` (`42`) `num_mic`; `+0x30` (`48`) packed sample rate (`0x01003e80` → low 16 bits = `16000 Hz`); `+0x32` (`50`) `frame_len` (`256` samples = 16 ms); `+0xe4` (`228`) mode (`1`).
  - **Processed output argument**: In `mode=1`, `sseProcess` writes the denoised/processed speech into the **5th argument (`out_proc`)**, while the 4th argument (`out`) remains zero.
  - **`.bsd` profile selection (`/mnt/app/eso/sse/`)**:
    | File | Size | `num_mic` | `frame` / rate | Live behaviour |
    |---|---|---|---|---|
    | `Siri_1.bsd` *(primary)* | `1286 B` | `1` | `256` @ `16 kHz` | Clean ASR dynamic range (`sse_out_peak` ~2700–31280); ~64 ms (4-frame) initial filterbank/AGC ramp |
    | `HFP_2_WB.bsd` *(fallback)* | `1659 B` | `2` | `256` @ `16 kHz` | 2-mic beamforming, but aggressive HFP AGC clips normal speech at `30000`, degrading Siri recognition |
    | `HFP_1_WB.bsd` | `1502 B` | `1` | `256` @ `16 kHz` | Single-mic HFP profile |
    | `SDS_1.bsd` | `1286 B` | `1` | `256` @ `16 kHz` | Returns `rc=293` after frame 0 without additional state |
- **Wired `107` pipeline**: `48 kHz` (`768` frames) → 3:1 boxcar decimation → `16 kHz` (`256` frames, exact 1:1 match with `Siri_1.bsd`) → `sseProcess` → 2:3 linear interpolation → `24 kHz` (`384` samples = `768` B) in **Big-Endian (`BE`)** `S16` PCM (verified: `LE` `be=0` fails Siri recognition completely). RTP header: `V=2`, `PT=107`, `SSRC="SIRI"`, `rtp_ts += 384`. Fallback path uses `+6 dB` saturated `ch0` 2:1 decimation if `libsse.so` or `.bsd` fails.

### 4. Phone call coexistence (`audio_type=3`) & follow-up behaviour
- With `enhancedSiri`, iOS intentionally keeps `107 OutOfBandAVVCAudio` open for several seconds after Siri finishes speaking to allow conversational follow-up queries without re-pressing the button.
- Because `sse_bundle_1` is owned by `siri_oovc_tx_thread` while `107` is open, placing a phone call (`audio_type=3`) would leave `sseProc` unable to drive `mic2_dio` (`zero_reads=1815, had_nonzero=0`).
- `hook/audio/audio_hook.c` calls `siri_mixable_set_call_active(1)` in `AudioStreamPrepare` for `SPA_DIO_AUDIO_TYPE_TELEPHONY` (synchronously waiting up to 150 ms on `g_call_cond` for `siri_oovc_tx_thread` to close `sse_bundle_1`), and `siri_mixable_set_call_active(0)` on `prepare_failed`, `AudioStreamStop`, and `snd_pcm_close(mic2_dio)`.

---

## 📶 Wireless CarPlay architecture (`Opus` + `ChaCha20-Poly1305 AEAD`)

Over wireless CarPlay, iOS excludes legacy PCM bits (`0x40`) in `APCarPlayAudioFormatsCreate` and encrypts every stream derived from `streamConnectionID` even when `has_shk=0`:

1. **`/info` hook ordering & codec advertisement (`hook/wireless/advertisement.c`)**:
   - `cp_advertisement_info` runs in `.on_server_info_final` *after* `siri_mixable_on_server_info` (`.on_server_info`). It must preserve `type=106` and `type=107` entries (instead of stripping `type != 100 && type != 101`) and OR `CP_AUDIO_OPUS` (`(1<<28) | (1<<29) | (1<<30)`) when `cp_wireless_audio_enabled()` is active. Wired CarPlay remains PCM `0x40` only.
2. **SETUP exemption & key derivation (`hook/wireless/media.c`)**:
   - `cp_media_prepare` exempts `106` and `107` from slot rejection (`-6735 kUnsupportedErr`), derives 32-byte ChaCha20-Poly1305 keys from `DataStream-Salt<streamConnectionID>`:
     - `106`: `DataStream-Output-Encryption-Key` (`aux106_key`, RX read key)
     - `107`: `DataStream-Input-Encryption-Key` (`aux107_key`, TX write key)
   - Claimed by `siri_mixable_hook.c` via `cp_media_aux_claim(session, type, key)`.
3. **RTP AEAD & Opus transcoding (`hook/siri/siri_mixable_hook.c`)**:
   - **Wire packet layout**: `[12B RTP header] + [ciphertext] + [16B Poly1305 tag] + [8B LE nonce]`, with `8B` AAD = `rtp_ts (4B) || SSRC (4B)`.
   - **`106` RX (`0x20000000` 24 kHz / `0x40000000` 48 kHz)**: `cp_pair_open` decrypts packets (`n > 36`) and feeds `opus_decode` directly rather than `cp_audio_codec_decode` (because iOS can send multi-frame Opus packets such as TOC `0x62` = 2×20 ms = 40 ms / 960 samples, which `cp_audio_codec_decode` rejects when `n != 480`). Live `ts_delta` is `480` @ 24 kHz and `960` @ 48 kHz.
   - **`107` TX (`0x10000000` 16 kHz Opus)**: `Siri_1.bsd` outputs 16 kHz directly, accumulated into `320`-sample (20 ms) frames for `cp_audio_codec_encode` (`OPUS_APPLICATION_VOIP`, `rtp_ts += 320`), sealed with `cp_pair_seal`, and sent as `12 + enc_len + 24` bytes.
   - **Note on first post-boot wireless session**: On MHI2Q, the first wireless session after boot (~12 s after init) tears down (`teardown: cleared enhancedSiri session`) and reconnects ~5 s later during stock BT RFCOMM → Wi-Fi handoff; subsequent sessions remain stable.

---

## 🔇 Acoustic Echo Cancellation (AEC) & Mic Sensitivity Investigation

Firmware inspection (`MHI2Q_ER_AUG22_P5092_MU1329`: `libsse.so`, `sseProc`, `Siri_1.bsd`, `deva-ctrl-qc.so`) and live QSA capture probes on the vehicle established why `107` currently runs without AEC and what remains for future work:

- **Nuance AEC exists in `libsse.so` & `Siri_1.bsd`**: `libsse.so` exports `sseAcousticEchoProcess` / `sseRefLatencyEstGetData`, and `Siri_1.bsd` includes a 318-byte `SSE_AEC_Config` block (`sseProcess` activates the reference path when both the 3rd arg `ref_in_ptrs` and 6th arg `ref_out_ptrs` are non-`NULL`).
- **No QSA speaker-reference loopback on `platform_id=mib2`**:
  - Audi's own `sseProc` passes `NULL` for the 3rd and 6th arguments at both `sseProcess` call sites.
  - `deva-ctrl-qc.so` only creates `/dev/snd/ref_chc` on the `mmxf` (`TDM_MMXF`) development platform, not on `platform_id=mib2` (`io-audio` in production).
  - Live QSA capture probes while FM radio and CD playback were active showed `/dev/snd/ent1` (`pcmC0D21c`) returning all zeros (`peaks=(0, 0)`) and `sse_bundle_1` (`pcmC0D27c`) returning active cabin mics on `ch0`/`ch1` with `ch2=0`.
  - Non-CarPlay audio (FM/DAB radio, CD/DVD) is routed via the RCC / MOST hardware path directly to the amplifier and never traverses QSA capture on the MMX2QC CPU.
- **Implemented mitigations (`siri_mixable_hook.c` + `audio_hook.c`)**:
  1. **`106` TTS echo suppression (`siri_aux_track_tts` / `siri_aux_tts_is_active`)**: mutes `107` uplink while `106 AudioAux` outputs non-silence (`abs(sample) >= 250`, +`350 ms` acoustic tail; disable with `CARPLAY_SIRI_SUPPRESS_TTS_ECHO=0`). Prevents Siri from self-barge-in during prompts and SMS readback.
  2. **Pre-AGC noise gate & output attenuation (`siri_mic_gate_process`)**: measures raw `sse.in0` peak before `Siri_1.bsd` AGC (`CARPLAY_SIRI_MIC_GATE_THRESHOLD`, default `550`, `0` = disabled; `400 ms` hold, `160 ms` release) and scales post-SSE `byp0` (`CARPLAY_SIRI_MIC_GAIN_Q15`, default `24576` / `-2.5 dB` open, `-10 dB` floor when closed) so quiet cabin/radio/CD bleed is not boosted.
  3. **CarPlay `103` / `mpl5_dio_ent` ducking (`spa_siri_duck_q15` / `spa_siri_duck_s32`)**: attenuates CarPlay media by `-12 dB` (`CARPLAY_SIRI_MEDIA_DUCK_Q15`, default `8192`, `32768` = off) while `siri_mixable_is_active()` is true.
  4. **Future CarPlay-only software AEC (`103` + `106`)**: if driver barge-in during `106` TTS is needed later, `103` + `106` could be mixed at `16 kHz` in `smartphone_integrator` through a latency-compensated ring buffer and passed as `ref_in_ptrs` / `ref_out_ptrs` to `sseProcess`.

---

## 🧪 Verification

- **Host tests**: `tests/siri_mixable_test.c` (compiled with `-Wall -Wextra -Werror -fsanitize=address,undefined`) covers mode parsing, `'zll '` matching/ACK, `PROBE`/`INFO_ONLY`/`NEGOTIATE` `/info` & `SETUP` mutations, `106`/`107` stream parsing, teardown handling, and `test_mic_gate_and_gain` (noise gate, hold/release, `106` TTS echo suppression). `scripts/test_audio_interposers.sh` verifies `audio_hook.c` integration.
- **Vehicle-verified (Audi Q5 MHI2Q + iPhone 13 mini, iOS 27.2.1)**:
  - Wired: Siri button + voice mixing over music (`106` → `ann3_dio_ann`), native `libsse.so` + `Siri_1.bsd` mic capture (`107`), post-Siri phone calls with working `mic2_dio`, and MMI radio/media resume.
  - Wireless: Buffered music (`103`), Siri button + voice mixing (`106` AEAD + Opus 24/48 kHz), mic capture (`107` `Siri_1.bsd` → Opus 16 kHz + AEAD), and post-Siri calls.

Related: [Enhanced Siri Contract](ENHANCED_SIRI_CONTRACT.md) · [Call and Siri Routing](../audio/CALL_AND_SIRI_ROUTING.md) · [CarPlay Feature Survey](CARPLAY_FEATURE_SURVEY.md).
