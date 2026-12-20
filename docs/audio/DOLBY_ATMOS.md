# Dolby Atmos

*What "Dolby Atmos" actually is on the CarPlay wire, why phone-side realtime spatial is blocked, and what HSSR borrowed from Dolby's own spatial DSP — and where it deliberately diverges.*

---

## 🎯 The two questions

"Dolby Atmos on CarPlay" is **not a wire codec**. It is a *content tier*: the phone picks the Atmos rendition of a track and renders it on-device into whatever buffered transport the car accepts. Statically, iOS 27's screen-receiver mask names **AAC-ELD 5.1.2** (bit 42) as the spatial format; **on this car the Atmos tier actually arrived as APAC** on the buffered type-103 stream — index 65 (5.1, UI badge "Dolby Atmos") or 66 (5.1.2, 8 channels) — and an AAC 5.1.2 offer (index 40) was never selected **[car]**. Dolby EC3/DDPLUS never crosses the CarPlay link, and raw multichannel PCM is never offered on the realtime stream.

Two very different "Dolby" questions live here — keep them separate:

1. **The transport question** — what Atmos *is* on the wire, and why the phone won't send it to us in real time.
2. **The DSP question** — how Dolby distributes objects to a surround field, and what principles [HSSR](archive/HSSR_MODEL.md) borrowed.

> **Scope & honesty.** This is analysis, **not** a redistribution of anything Dolby. **The Dolby binary, Dolby's own PDF, and our raw RE dumps have been removed from the repo** — Dolby-proprietary material is not kept here; this analysis is the only retained Dolby artifact. Numbers below are results of our *own* reverse-engineering (static disassembly + Unicorn emulation of extracted kernels). Provenance: `docs/research/DOLBY_ATMOS_TEARDOWN.md`.

## ⚙️ Two CarPlay audio streams

```mermaid
flowchart TB
  accTitle: Two CarPlay audio streams
  accDescr: The realtime type-100 stream is PCM stereo with spatial gated off phone-side, while the buffered type-103 stream carries lossless and Atmos content that our hook supplies.
  iphone["iPhone CarPlay session"]
  realtime_100["type-100 realtime PCM only"]
  realtime_stereo["48k/16 stereo, spatial gated"]
  buffered_103["type-103 buffered media"]
  buffered_codecs["AAC-LC 23 or APAC 65/66"]
  iphone --> realtime_100 --> realtime_stereo
  iphone -->|hook supplies| buffered_103 --> buffered_codecs
  classDef primary fill:#dbeafe,stroke:#2563eb,stroke-width:2px,color:#1e3a5f
  classDef success fill:#dcfce7,stroke:#16a34a,stroke-width:2px,color:#14532d
  classDef warning fill:#fef9c3,stroke:#ca8a04,stroke-width:2px,color:#713f12
  class iphone primary
  class realtime_100 warning
  class buffered_103 success
```

The realtime stream is PCM passthrough only — stock 210 libairplay never decodes AAC (`AudioConverterNew_compat` is a dead stub). `[car]`: realtime CarPlay = `'lpcm'` 48 kHz/16/stereo on `mpl5_dio_ent`. The hook upmixes that stereo media PCM itself (controlled live by the MMI UpMix setting). See [Stereo to 5.1 Upmix](STEREO_TO_5_1_UPMIX.md) for how both streams feed the pipeline.

## 🔍 What "Dolby Atmos" is on the transport

It is a content tier the phone renders into a buffered multichannel transport; the "Dolby" flag switches **content, not transport** (`[model]`, static RE of the iOS 27 shared cache, high confidence):

- The iOS 27 screen-receiver format mask is `0x1440800` (non-spatial) vs `0x40001440800` (spatial-allowed). The delta is **exactly one bit — 42**.
- The 48 kHz multichannel bits are all **AAC/ALAC**: bit 39 = AAC-LC 5.1, bit 40 = AAC-LC 5.1.2, bit 41 = AAC-ELD 5.1, **bit 42 = AAC-ELD 5.1.2 (the spatial bit)**. The transport selector `APAudioFormatSelectTransportFormatForAudioSourceInputFormat` — which, since its 44.1 kHz base mask cannot match our 48 kHz realtime advert, governs the **buffered** stream — has the entire vocabulary {21,22,23,39,40,41,42} — **no PCM bit and no EC3/DDPLUS bit can ever be selected.** Dolby DDPLUS (bit 50) is absent from the mask entirely.
- The `DCXEnabled` accessory flag maps to `dolbyAtmosAudioSupported`; when set, the phone fetches the Atmos rendition of the track, renders that master on-device, and ships it in the negotiated buffered transport — statically AAC 5.1.2, on this car APAC. So: **Dolby = the source tier; the buffered codec = the wire.** Full bit/index table: [iOS CarPlay Spatial Wireformat](../reference/IOS_CARPLAY_SPATIAL_WIREFORMAT.md).

External corroboration: Volvo's CarPlay "Spatial Audio, powered by Dolby Atmos" (EX90/EX60/ES90, Bowers & Wilkins only, announced 2026-08-28) ships as a *car-side* software update, consistent with a car-side buffered implementation rather than a bit flip.

### What the Atmos flag does on the phone

Traced in iOS 27 `MediaToolbox` + `AirPlaySupport` **[decompile]** — it selects a different *asset*, never a different wire format:

1. `FPSupport_GetAtmosSupport@0x196E415B8` reads Atmos support as a property of the current output device (the `ac3/ec3/atmosIsDecodable … atmosCanPassthrough` booleans).
2. `itemfig_isAtmosSupported@0x1970D46DC` accepts an item if the route can pass Atmos through, **or** `itemfig_isSpatializationAllowed@0x1970D4BBC`, **or** a channel-count check that actually compares against `16` — a buffered-AirPlay sentinel (`FPSupport_GetMaxPhysicalOutputChannelCount@0x197315E4C` returns 16/2 for a buffered output, the real count for an ordinary route) — so a 6-channel CarPlay route alone does **not** unlock the tier.
3. HLS alternate selection then fetches the Atmos rendition (`FigAlternateSelectionUtility_AlternateListHasATMOSAlternate@0x196E2F9A0`, `HighestAtmosBitrateFilter@0x196CFDB74`, preference `AutoSwitchAtmosVariants`), and the phone renders that master into the route's transport.

The accessory's `DCXEnabled` Bool (wire key, inside `mainBufferedInfo`) sets both CarKit `dolbyAtmosAudioSupported` (ivar `+0x16`) and `AirPlaySender`'s `kAPEndpointDescriptionProperty_SupportsDCXForSpatialAudio` (`_airPlayDescription_isDCXSupportedForSpatialAudio@0x2511545A8` → `kAPSAudioProtocolDriverHoseProperty_IsDolbyCertified`). In iOS 27 `AirPlaySender`, `_APSBadgingFormatInfoCopyBadgeType@0x22663D760` first derives `DolbyAtmos` / `DolbyAudio` from the streamed codec and channel layout, and then `_bufferedAudioEngine_updateInternalBadgeInfoAndPostNotificationIfNecessary@0x251053404` checks `IsDolbyCertified` on the active stream hose — if `DCXEnabled` is absent or false, it **overwrites** the badge dictionary to `kAPSBadgingFormatInfoType_AppleSpatialAudio` ("Spatial Audio") even while discrete 5.1.2/5.1 APAC is playing **[decompile] · [car]**. The hook therefore sets `mainBufferedInfo = { DCXEnabled: true }` (using `libairplay.so`'s `kCFLBooleanTrue` singleton) whenever discrete multichannel APAC (5.1 or 5.1.2) is negotiated, and omits `mainBufferedInfo` when Spatial Audio is off (`hook/audio/audio_hook.c`).

### The head unit's own Dolby decoder — present, licensed, irrelevant

The MU1316 image carries a real Dolby Digital Plus decoder on the **local-media** path, never wired into CarPlay: Cinemo wrapper `libNmeAudioDolby.so` (`NmeCreateCodecDDPRef@0x6f38`, licence check at `0xab04`) over the core `libNmeAudioDpcm.so` (exports `NmeGetDDPIUDCAPIVersion@0x4d84` → API `0x00010001`, `NmeCreateDDPIUDC@0x4fe0`, `NmeDDPIUDCVerify@0x51dc`, `NmeGetDDPIUDCChannelLimit@0x51c0`, …). The embedded signed licence decodes to project **1500**, `channel_limit` **6** (up to 5.1, not stereo-only), caps 2, API 1.1; it is signed, so the channel limit cannot be raised. `cinemo_classes.xml` registers `AC3;EC3;EAC3`. It decodes DD+, **not APAC** and not an object renderer. Probe indices 50 (`DDPLUS/48000/5.1`) and 53 (`DDPLUS/48000/9.1.6`) were once exposed as fail-closed type-103 options; the phone never selected them and the current code no longer accepts them (`hook/audio/audio_hook.c:794-826`, `:910-916`). **[decompile]** · **[code]**

## 📦 How Atmos content reaches us — the buffered path

Since spatial rides the buffered stream and the stock stack never opens it, **our hook supplies the type-103 buffered stream itself**: APAP BE32 framing + ChaCha20-Poly1305 auth + TLV/cookie extraction, then decode via `libcarplay_apac.so` (APAC) or Cinemo `libNmeSDK.so` (AAC-LC index 23). The **inline magic cookie is the decoder authority** — not the APAP TLV index hint. Full receiver in [Buffered Audio Path](BUFFERED_AUDIO_PATH.md); decoders in [APAC Codec](APAC_CODEC.md) and [Cinemo AAC Decoder](CINEMO_AAC_DECODER.md); the PCM6 route to the amp in [Discrete 5.1 Routing](DISCRETE_5_1_ROUTING.md).

Channel handling: the APAC 5.1 decoder emits native order `C L R Ls Rs LFE`, permuted to CarPlay order `L R C LFE Ls Rs` (`hook/audio/spatial_downmix.c:47-69`, measured three ways in [APAC Codec](APAC_CODEC.md)). The APAC 5.1.2 decoder (index 66) emits native order `L R C LFE Ls Rs TFL TFR` **[car]**.

With the J525 5.1.2 firmware upgrade (`amp_upgrade_SWUP/`) and the 8-channel `deva_512` + `acdb_512` TDM route (`AUDIO_AMP_MODE=external_512` in `deploy/smartphone_integrator/carplay.env`), the hook sets `AUDIO_SPATIAL_ATMOS=1`, advertises `[66, 65, 23]` (`APAC/48000/5.1.2`, `APAC/48000/5.1`, and `AAC-LC/48000/2.0`), and passes all 8 discrete channels (`L R C LFE Ls Rs TFL TFR`) end-to-end into the amplifier's discrete height speakers **[car]**. On a stock 6-channel external amplifier (`AUDIO_AMP_MODE=external`), `AUDIO_SPATIAL_ATMOS=0` keeps `[65, 23]` (`5.1` + stereo) as the buffered offer; if index 66 is decoded on a 6-channel sink, the hook falls back to its explicit 8→6 downmix/drop helper (`hook/audio/spatial_downmix.c:71-98`).

## ⚠️ Why phone-side spatial over the realtime stream is blocked

The cheap lever — "advertise a multichannel bit on the realtime stream" — is **exhausted; the gap is entirely phone-side** `[car]`:

| tuned bit | offered realtime mask | phone selected |
|---|---|---|
| 44 `PCM/48000/16/5.1` | `0x100000008010` | `0x8000` = **stereo** |
| 42 `AAC-ELD/48000/5.1.2` (iOS's own spatial bit) | `0x40000008010` | `0x8000` = **stereo** |

- **The hook first aimed at the wrong bit** — bit 44 (`PCM/48000/16/5.1`) is a buffered/HomePod-class format not present in the screen-receiver mask at all. The code still adds bit 44 to the type-100 offer as a harmless "PCM fallback" whenever `AUDIO_SPATIAL=1` (`hook/audio/audio_hook.h:42`, `hook/audio/audio_hook.c:451-461`); the phone keeps selecting stereo.
- **Both bits were offered live and refused.** Interposition provably reached negotiation; advertising is not sufficient.
- **The named gate:** `APAudioFormatIsScreenSpatialAudioReceiver` returns 0 unless the phone-side feature flag `ScreenSpatialAudioReceiver` is enabled — an argument-less gate upstream of anything the accessory advertises, plus a device-model check. The handset was an iPhone 17 Pro Max on iOS 27 beta 6, so "device too old" is ruled out. Nothing in `/info` can flip that flag.

So multichannel on CarPlay lives only on the **buffered** stream; the realtime lever cannot touch it. On a **stock** J525 amplifier (`AUDIO_AMP_MODE=external`), stock `deva` and stock V850 MOST labels (`0x13`/`0x14` = BCL/BCR) only carry 6 discrete channels (`5.1`). With the custom J525 5.1.2 firmware (`amp_upgrade_SWUP/`) plus `deva_512` + `acdb_512` (`AUDIO_AMP_MODE=external_512`), MOST labels `0x0D`/`0x0F` carry discrete `TFL`/`TFR` heights over all 8 channels end-to-end **[car]**. See [Virtual Cabin and Amp RE](VIRTUAL_CABIN_AND_AMP_RE.md).

## 📊 The Dolby DSP teardown

We reversed Dolby's **desktop** spatial component `DolbyAudioProcessing.dll` to learn its distribution math, running the surround-decoder kernels in Unicorn on controlled complex inputs. The Windows component was never run end-to-end, so individual-kernel math is verified but the active profile / full PCM path / channel names / LFE path are not.

```mermaid
flowchart TB
  accTitle: Dolby object distribution chain
  accDescr: Complex bins produce band statistics and a quantized direction, split into a directional pair and a residual distributed across two or five streams then summed and routed.
  complex_bins["77 complex L/R bins"]
  band_stats["20-band S D C stats"]
  direction_sector["direction in 1024 sectors"]
  directional_pair["directional pair phase-coded"]
  residual_split["residual I minus P"]
  two_stream["two-stream residual matrix"]
  five_stream["five-stream delayed residuals"]
  summed_output["summed output about +1 dB"]
  complex_bins --> band_stats --> direction_sector
  direction_sector --> directional_pair --> summed_output
  direction_sector --> residual_split
  residual_split --> two_stream --> summed_output
  residual_split --> five_stream --> summed_output
  classDef primary fill:#dbeafe,stroke:#2563eb,stroke-width:2px,color:#1e3a5f
  classDef success fill:#dcfce7,stroke:#16a34a,stroke-width:2px,color:#14532d
  class complex_bins primary
  class residual_split,five_stream success
```

Key reconstructed facts (**our RE, verified by emulation**):

- **Residual, not rear-only.** The residual is mixed into *five* outputs including front and centre; the surround pair carries a **negative cross term ≈ −0.18** (the decorrelation seed we borrowed). The directional signal is phase-rotated *before* the residual is added, so "surround = a 90° shift" is explicitly wrong.
- **Decorrelation by per-bin delay** (5-stream mode): three streams built from residuals delayed by frequency-dependent taps (larger at low frequency). **The kernel call period is unknown**, so these taps cannot be converted to milliseconds — the single biggest open number.
- **Attack/transient detector:** slow energy history `H ← βH + (1−β)E`; transient weight `clamp(0.5017·log2(0.5012·E/H), 0, 1)` (0 at +3 dB → 1 at +9 dB, as the formula gives and the HSSR port documents at `hook/audio/hssr_dsp.c:1170-1171`), `β ≈ 0.98169` per Dolby unit. On a transient, front coefficients rise and surround coefficients fall — Dolby pulls the transient toward the front to reduce spatial smear. The two matrices crossfade with a power-normalizing form `M = (w·M_transient + b·M_steady)/sqrt(1+2ρwb)`, `b = sqrt(1−w²)` — the same energy-conservation form HSSR reuses as `r* = sqrt(1−b²)`.

## 💡 Historical note: what HSSR borrowed (retired; replaced by SCENE)

> **Current runtime:** The shipped upmixer is now **SCENE** (`hook/audio/scene_engine.c` + `hook/audio/stereo_upmix.c` + `models/scene-masknet-v2/scene_masknet_v2.bin`), configured via `deploy/smartphone_integrator/carplay.env`. The legacy `hssr_dsp.c` renderer was retired at tag `upmix-universal-last-2026-10-09`; the notes below preserve what the earlier HSSR prototype borrowed from the Dolby teardown.

In the archived HSSR renderer (`hook/audio/hssr_dsp.c` at tag `upmix-universal-last-2026-10-09`), all three principles sat behind feature flags:

| Principle | How HSSR uses it |
|---|---|
| Energy-conservation ceiling on object transfer (`AUDIO_STEREO_FRONT_RETENTION`) | front keeps `r`, rear gets `b`; conserving point `r* = sqrt(1−b²)`. At `b = 0.40`, `r* = 0.917` (−0.75 dB). **`r*` is an upper bound, not a target** — at `r*` the object localizes back in front. Shipped `r = 0.5` |
| Per-frequency bed delays + delayed cross term (`AUDIO_HSSR_BED_DELAYS`) | only the bed is delayed, via a 16-hop per-bin ring with per-band delays of 1–15 hops, different for Ls and Rs; each side mixes `0.79·now + 0.60·delayed_same − 0.14·delayed_opposite` (unit energy) (`hook/audio/hssr_dsp.c:52-63`, `:1190-1313`); the object stays coherent |
| Attack "collapse to one point" (`AUDIO_HSSR_BED_ATTACK`, `AUDIO_HSSR_ATTACK_COLLAPSE`) | Dolby's detector constants ported (`0.5017·log2(0.5012·E/H)`, `β = 0.9637` per hop = 0.98169 per unit, two units per hop) (`hssr_dsp.c:65-66`, `:1171-1189`) |

The −0.18 cross term with `1/sqrt(1+0.18²)` scaling was the plan's first form (`docs/audio/UPMIX_CALIBRATION_AND_TUNING.md`); the code ships the 0.79 / 0.60 / 0.14 split above.

Plus a bonus fix: ungated retention kept each bright object's treble in the front (+1.3 dB in the front 2–16 kHz, per `hssr_dsp.c:1576-1578` and `carplay_startup.sh:79-80`). The fix — a frequency-dependent retention taper, library default `1000:2500 Hz` (`hook/audio/stereo_upmix.h:42-43`) — is the analogue of Dolby's front-vs-surround voicing and ships with retention 0.5. See [HSSR Model](archive/HSSR_MODEL.md).

## ❌ Where HSSR deliberately differs

- **The "second scene" — the dominant object is sent to the REAR.** Dolby never moves the dominant object backward; only the residual goes back. HSSR intentionally sends masked objects to the rear at ×0.40 with a **12 ms precedence delay** (`hook/audio/stereo_upmix.h:31`), keeping up to half of each in front below the 1–2.5 kHz retention taper (shipped retention 0.5). This is the fundamental divergence.
- **Attack direction is owner-conditional, not always-forward.** Dolby collapses the ownerless residual forward every time; HSSR collapses toward the *band owner* — rearward for a second-scene object, forward when unowned.
- **Object stays coherent** — only the bed is decorrelated and delayed.
- **Centre/front residual not copied** — HSSR keeps digital C = 0 (the Audi amp forms the centre) and offers an independent `front_retention` instead.
- **32 control bands vs Dolby's 20, and semantic protection** — no semantic vocal/bass protection was found in the Dolby kernel; HSSR's differentiator is the steep vocal/bass vetoes driven by the q6d and V11 class posteriors (`hook/audio/hssr_dsp.c:613-680`).

## ⚠️ Established vs hypothesis

**Established (verified by emulation):** the `(I−P)` residual extraction; direction `= atan2(2C,D)` over 1024 sectors; the two-stream residual matrix incl. the ≈ −0.18 cross term; the five-stream delayed structure; the attack detector constants; the power-normalized crossfade; the ≈ +1 dB output gain.

**Hypothesis / open** `[open]`:

- **Kernel call period** — the unit of every Dolby delay. 64 samples → ~32–43 ms (decorrelation); 1024 samples → 64–660 ms (not decorrelation, would invalidate our borrowed table). Unresolved; the shipped HSSR bed-delay table assumes 64-sample units (`hook/audio/hssr_dsp.c:52-55`).
- Which distribution mode (2- vs 5-stream) is active; the 20-band boundaries in Hz; channel names, output order, and the LFE path.
- Whether the Dolby chain is even active for ordinary stereo, and whether the DLL can emit plain multichannel PCM — only diagnostic string names exist.
- **That Dolby is better than HSSR** — no listening comparison was done; superiority and gain magnitude are explicitly **not** established.

**Bottom line.** On the wire, "Dolby Atmos on CarPlay" is Atmos-tier *content* the phone renders on-device into a **buffered type-103** transport — APAC 5.1/5.1.2 on this car, AAC 5.1.2 (bit 42) in the static screen-receiver mask — never EC3/DDPLUS, never realtime multichannel PCM — and phone-side realtime spatial is blocked by an accessory-invisible feature flag. As a *design source*, Dolby taught us residual distribution, decorrelation-by-delay, energy conservation and transient collapse; but HSSR's second-scene rear routing is a deliberate departure, and we have never demonstrated Dolby is the better renderer. Traps in [Landmines](../LANDMINES.md).

**Related:** [Upmix Literature](UPMIX_LITERATURE.md) (the separation and upmix papers around this teardown) · [Virtual Cabin and Amp RE](VIRTUAL_CABIN_AND_AMP_RE.md#the-8-channel-sink-is-rear-71-not-512) (why there is no height output) · [CarPlay Feature Survey](../altscreen-and-video/CARPLAY_FEATURE_SURVEY.md) (which CarPlay features ride the same session).


---

## 📚 Sources

Merged originals were removed from the tree after this note absorbed them; they remain in git history (commit 23972aa).

- `AUDIO` — §7 Dolby licence decode, §12–§18 the EC3-vs-AAC-vs-PCM transport debate, §17 the Atmos content switch, §25 live refusals.
- `CARPLAY_SPATIAL_DOLBY_PLAN` — the superseded first plan (Atmos = `EC3/48000/7` via `libNmeAudioDolby`).
- `HANDOFF_SPATIAL_AUDIO` — index 65/66 live results, badge behaviour, the target Dolby decoder exports.
- `AUDIOTYPE_DOLBY_AND_PCM_UPMIX` — why `audioType=media` and type 103 are not Atmos indicators.
- `SAD_HEADER` — "does iOS upmix stereo into spatial? No" (badging only).
- Research long-form: [DOLBY_ATMOS_TEARDOWN](../research/DOLBY_ATMOS_TEARDOWN.md) · [HSSR_UPMIX_MODEL](../research/HSSR_UPMIX_MODEL.md).

