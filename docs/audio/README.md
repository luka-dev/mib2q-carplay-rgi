# Audio

CarPlay supports stereo, SCENE UpMix, discrete 5.1, and discrete 5.1.2 Dolby Atmos. The installer writes `AUDIO_AMP_MODE` into `/mnt/app/root/hooks/carplay.env`: `external_512` (8-channel `deva_512` + `acdb_512`) when RCC coding identifies an external amplifier and the companion B&O J525 5.1.2 firmware marker (`/HBpersistence/SWDL/amp_512`, installed by [amp_upgrade_SWUP](../../amp_upgrade_SWUP/README.txt)) is present; `external` (6-channel `deva`) on stock B&O and Bose external amplifiers; `internal` (stereo with 48 kHz nav / 24 kHz voice rate upgrades only) on internal-amplifier cars; or `stock` when `deva-ctrl-qc.so` cannot be patched. B&O (5.1 and discrete 5.1.2) and Bose (5.1) have vehicle confirmations. The Spatial Audio, UpMix and per-source **Sound processing** profiles follow the same eligibility profile as the hook. [Installer policy](../../install_MoreIncredibleBash/mod/custom.sh) · [Amplifier coverage](ODIS_AMP_MAPPING.md)

CN K1004 and P1404 have buffered-audio profiles. Native Spatial playback on each firmware still needs an in-car confirmation with a discrete track. [CN profile history](../releases/RELEASE_MHI2Q-2026-11-11.md) · [Playback and amplifier compatibility](../../README.md#audio-and-upmix)

## 🔊 Processing

Buffered type-103 audio is decoded according to its inline cookie. Stereo enters SCENE (with optional **Height effect** on `external_512`); APAC 5.1 uses the discrete 6-channel reorder (with optional **Height effect** on `external_512`); and APAC 5.1.2 (`external_512` only) plays natively as discrete 8-channel `L R C LFE Ls Rs TFL TFR`. Realtime type-100 media has a separate SCENE instance. Calls and announcements use their dedicated routes.

MMI provides **Spatial Audio** (On / Off) and **UpMix** (**Off / Normal / Intense**) under **CarPlay settings**, plus per-source **Sound processing** profiles (**General**, **CarPlay 2.0**, **CarPlay 5.1**, and **CarPlay 5.1.2** on `external_512`) under **Sound → Sound effects → Sound processing**. Engine calibration is compiled into the hook. SoundCheck applies buffered programme gain and is confirmed working in vehicle use.

```mermaid
flowchart LR
  accTitle: Current audio paths
  accDescr: Buffered decoded stereo and realtime media feed scene synthesis, discrete 5.1 is reordered with optional height synthesis on 5.1.2 systems, and discrete 5.1.2 passes through natively to an upgraded B&O J525 amplifier. Internal amplifier cars retain stock stereo.
  buffered[Buffered audio] --> decode[Decode by cookie]
  decode --> scene[SCENE stereo synthesis]
  decode --> discrete51[Discrete 5.1 reorder]
  decode --> discrete512[Discrete 5.1.2 passthrough]
  realtime[Realtime media] --> scene
  scene --> output[PCM6 / PCM8 to external amplifier]
  discrete51 --> output
  discrete512 --> output
  internal[Internal amplifier] --> stereo[Stock stereo]
```

## 📚 Runtime guides

| Guide | Content |
| --- | --- |
| [Stereo to 5.1 Upmix](STEREO_TO_5_1_UPMIX.md) | Processing, live settings, fixed calibration and SoundCheck |
| [Discrete 5.1 Routing](DISCRETE_5_1_ROUTING.md) | Channel order, deva geometry, SAD and external routing |
| [Buffered Audio Path](BUFFERED_AUDIO_PATH.md) | Negotiation, control methods, APAP framing and codec switching |
| [Buffered Playback Lifecycle](BUFFERED_PLAYBACK_LIFECYCLE.md) | Queue, pause/resume, QSA ownership and feedback |
| [Call and Siri Routing](CALL_AND_SIRI_ROUTING.md) | Voice formats, gain and media/telephony priority |
| [Navigation Prompt Mixing](NAV_PROMPT_MIXING.md) | How far CarPlay music dips under navigation prompts: Stock, Gentle, Minimal |
| [Scene Backend Deploy](../build-and-deploy/SCENE_BACKEND_DEPLOY.md) | Build, package and verify the audio payload |

## 🔧 Codecs, amplifiers and hardware

| Reference | Content |
| --- | --- |
| [Amplifier compatibility and ODIS mapping](ODIS_AMP_MAPPING.md) | B&O, Bose, B&O Advanced and internal DSP routing |
| [Internal Amp Path](INTERNAL_AMP_PATH.md) | RCC coding, the stereo gate and internal DSP constraints |
| [QNX Audio Topology](QNX_AUDIO_TOPOLOGY.md) | QSA, deva, CSD, LPASS, SAD and MOST |
| [Virtual Cabin and Amp RE](VIRTUAL_CABIN_AND_AMP_RE.md) | B&O J525 matrices and DSP topology |
| [J525 Wiring and Speakers](J525_WIRING_AND_SPEAKERS.md) | Speaker circuits and DSP slot mapping |
| [Speaker Reference](SPEAKER_REFERENCE.md) | Every driver: position and aim, what it plays, its circuit, which band who can play, what is unknown |
| [SHARC DSP Blocks](SHARC_DSP_BLOCKS.md) · [SHARC B Processors](SHARC_B_PROCESSORS.md) | Amplifier kernels, controls and calibration banks |
| [APAC Codec](APAC_CODEC.md) · [Cinemo AAC Decoder](CINEMO_AAC_DECODER.md) | Decoder ABI, cookies, layouts and validation |
| [Dolby Atmos](DOLBY_ATMOS.md) | Content formats and the CarPlay transport boundary |

## 🧪 Development references

The [scene algorithm](UPMIX_SCENE_ALGORITHM_2026-10-08.md) retains the mathematical derivation and implementation experiments. [Vocal experiment](UPMIX_VOCAL_EXPERIMENT.md), [front height reconstruction](FRONT_HEIGHT_RECONSTRUCTION.md), [height lab comparison](HEIGHT_LAB_COMPARISON.md), [compute budget](UPMIX_COMPUTE_BUDGET.md), [datasets and teachers](UPMIX_DATASETS_AND_TEACHERS.md), and [literature](UPMIX_LITERATURE.md) provide research context. Use the runtime guide above for current parameters.

[Audio history](archive/README.md) contains retired models, old tuning and listening journals. [Documentation home](../README.md).
