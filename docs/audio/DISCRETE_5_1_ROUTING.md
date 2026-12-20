# Discrete 5.1 and 5.1.2 Routing

APAC 5.1 (and APAC 5.1.2 Dolby Atmos on upgraded B&O J525 systems) from buffered type 103 is decoded, reordered to **`L R C LFE Ls Rs`** (6ch) or **`L R C LFE Ls Rs TFL TFR`** (8ch), and sent to the external amplifier. With Spatial Audio enabled it bypasses SCENE stereo synthesis. Both discrete 5.1 and discrete 5.1.2 are confirmed working in the vehicle.

## Centre management

On the upgraded `clear_512` eight-channel route, **Sound effects → Sound processing → CarPlay 5.1** and **CarPlay 5.1.2** each have a **Centre management** switch. Both default to On and save independently. For isolated channel sweeps, turn the corresponding switch Off and check Centre balance and Height bass management separately.

The MMI adds the front pair to C after existing height processing. At 0 dB Centre balance and below the limiter threshold, the result is `C + 0.56234133 × (L + R)`. The [stock matrix](VIRTUAL_CABIN_AND_AMP_RE.md) feeds each front input to the centre bus at −8 dB. The clean amplifier retains −3 dB on the C path, so the MMI adds each side at −5 dB. Centre balance scales the entire result. The peak guard reduces only the added signal. Live switching fades the contribution over 20 ms.

This feed includes panned instruments and can narrow the front stage. It leaves the other output channels unchanged and does not require a J525 reflash. Stereo, including UpMix, and the stock six-channel route bypass the feed.

## ⚙️ End-to-end path

```mermaid
flowchart LR
  accTitle: Discrete multichannel audio
  accDescr: The inline cookie selects APAC decode, the hook reorders six or eight channels, and the patched deva and ACDB geometry feed CSD and the MOST external amplifier route.
  apac[APAC decode] --> reorder[Channel reorder]
  reorder --> qsa[PCM6 or PCM8 / 48 kHz / S32_LE]
  qsa --> deva[deva DMA + CSD / ACDB geometry]
  deva --> most[SAD and MOST]
  most --> amp[External amplifier]
```

| Boundary | 5.1 (`external`, 6ch) | 5.1.2 (`external_512`, 8ch) |
| --- | --- | --- |
| Decoder → hook | APAC 5.1 decoder order `C L R Ls Rs LFE` | APAC 5.1.2 decoder order `C L R Ls Rs LFE TFL TFR` (classified by inline cookie) |
| Hook → QSA | `L R C LFE Ls Rs`, six interleaved S32_LE samples per frame | `L R C LFE Ls Rs TFL TFR`, eight interleaved S32_LE samples per frame |
| QSA/deva | `mpl5_dio_ent`, 48 kHz 6-voice (`deva`) | `mpl5_dio_ent`, 48 kHz 8-voice (`deva_512`) + 8-channel `Speaker_cal.acdb` (`acdb_512`) |
| CSD | Device 78; 6-channel geometry at route attach | Device 78; 8-channel geometry at route attach |
| SAD | `ASAD=0xfc` (6 active channels) | 8 active channels (`L R C LFE Ls Rs TFL TFR`) |
| MOST / J525 | Stock external amplifier route (connection 162) | Upgraded B&O J525 firmware ([amp_upgrade_SWUP](../../amp_upgrade_SWUP/README.txt)) maps MOST labels `0x0D/0x0F` to discrete `TFL/TFR` height channels |

The buffered path processes samples in float32 and quantizes once at the S32 ring. The downstream MOST transport has its own slot width. [Audio hook](../../hook/audio/audio_hook.c) · [QNX Audio Topology](QNX_AUDIO_TOPOLOGY.md) documents CSD/LPASS, DMA, SAD and MOST byte layouts.

## 🔧 Driver geometry

The [deva patch](../stock-patches/deva-ctrl-qc.so.md) keeps capability records, active DMA geometry and the CSD session consistent. For 6-channel `external` systems, `mpl5_dio_ent` uses six voices and `0x4800` fragment size at the CSD boundary (768 frames / 16 ms at 48 kHz). For 8-channel `external_512` systems, the installer stages and atomically commits the paired `deva_512` (`deva-ctrl-qc.so`) and `acdb_512` (`Speaker_cal.acdb`) patches together whenever `/HBpersistence/SWDL/amp_512` is present.

CSD reads the static minimum geometry when the route attaches; changing only a later live PCM channel is insufficient. QSA can still convert stereo input on the patched driver. The installer keeps internal-amplifier systems on the stereo-music policy (`AUDIO_AMP_MODE=internal`).

Reproduce the 6-channel driver with [build_final.py](../../deploy/deva-ctrl-qc/build_final.py); both `deva` / `deva_512` and `acdb_512` are also applied on-unit by `binpatch.py`. `deva-ctrl-qc.so` is installed at `/mnt/app/armle/lib/dll/deva-ctrl-qc.so` and loaded by `io-audio`; a replacement becomes active after reboot. Use the [installation procedure](../build-and-deploy/DEPLOY_AND_RELEASE.md) for backups, replacement and uninstall.

## 🔍 Codec switching and live settings

The type-103 offer is `[65, 23]` on stock external amplifiers (`external`) and `[66, 65, 23]` on upgraded B&O 5.1.2 amplifiers (`external_512`). A session can switch codecs without a new SETUP. The **inline magic cookie** is the decoder authority; the SETUP format index is only an initial hint.

- Stereo decode enters SCENE according to **UpMix: Off / Normal / Intense** (with optional **Height effect** on `external_512`).
- APAC 5.1 with **Spatial Audio On** takes the discrete 5.1 reorder path (with optional **Height effect** on `external_512`).
- APAC 5.1.2 (`external_512`) with **Spatial Audio On** takes the discrete 8-channel passthrough path (`L R C LFE Ls Rs TFL TFR`).
- APAC 5.1 or 5.1.2 with **Spatial Audio Off** is folded to stereo, then follows the UpMix setting.

The buffered session keeps one 48 kHz / S32_LE output rail (`PCM6` or `PCM8`). Codec changes publish `EVT_AUDIO_FORMAT` (`0x0049`) to Java so the active **Sound processing** profile and Now Playing badge update seamlessly without reconfiguring the amplifier. See [Buffered Audio Path](BUFFERED_AUDIO_PATH.md) for cookies and [Stereo to 5.1 Upmix](STEREO_TO_5_1_UPMIX.md) for live controls.

## 🔊 Amplifiers and layout limits

All supported external amplifier families use the 6-channel multichannel path (`external`), including confirmed B&O and Bose support. Their downstream DSP matrices and sound controls differ; consult [ODIS Amp Mapping](ODIS_AMP_MAPPING.md#external-amplifier-support). Internal DSP speaker outputs do not imply a multichannel CarPlay input route; [Internal Amp Path](INTERNAL_AMP_PATH.md) explains the installer gate.

Discrete 8-channel **5.1.2 Dolby Atmos** (`external_512`) is supported on B&O J525 amplifiers (`AMP16bAPN` / `AMP16qAPN`) flashed with the companion SWUP package in [amp_upgrade_SWUP/](../../amp_upgrade_SWUP/README.txt) (reversible via [amp_rollback_SWUP/](../../amp_rollback_SWUP/README.txt)). Without the companion amplifier firmware, the installer selects the standard 6-channel 5.1 path. APAC decoder layouts are documented in [APAC Codec](APAC_CODEC.md).

## 🧪 Verification

Check the decoded layout, the QSA six-channel setup and the channel declaration together. Preserve feedback publication: the phone requires a valid audio clock even when the buffered writer temporarily owns the QSA handle. See [Buffered Playback Lifecycle](BUFFERED_PLAYBACK_LIFECYCLE.md).

Validate channel placement through CarPlay. A standalone `qsa_play` invocation does not establish the same SAD/session state. Earlier captures, bus traces and rejected hypotheses remain in the [archived routing investigation](../archive/snapshots-2026-10-29/audio/DISCRETE_5_1_ROUTING.md).
