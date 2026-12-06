# deva-ctrl-qc.so: six-channel audio path

## 📦 Selected Patch

Head unit file: `/mnt/app/armle/lib/dll/deva-ctrl-qc.so`. The full result `e2216037` is selected: the geometry `mpl5_dio_ent` is consistent across caps, active DMA, and CSD session, while the CarPlay navigation channels (`ann3_dio_ann`), voice/Siri channels (`ann4_dio_voice`), and telephony channels (`tel2_dio_phone`) are converted from stock 16 kHz to 48 kHz and 24 kHz.

| Property | Value |
| --- | --- |
| Stock and patched file size | 694904 bytes |
| Different bytes | 140 |
| SHA stock | `58dddcabaa94c2fecf989855a6f810ec219926f49669a0ed9482ed629fdc64b9` |
| SHA patched | `e2216037dcecf00040e69aaf84d7c9e3e390ac583849ab7b62f308eed2432b99` |
| Host reference output | [deva-ctrl-qc.so.patched](../../deploy/deva-ctrl-qc/deva-ctrl-qc.so.patched) |

## 🔧 Changes

Caps record `mpl5_dio_ent`, index 4: file `0xa6e04`, stride 48. VA table `0xa7d44`, file `0xa6d44`; for this data region, VA = file + `0x1000`.

| Field record | Stock | Full |
| --- | --- | --- |
| `+0x14 min_voices` | 2 | 6 |
| `+0x18 max_voices` | 2 | 6 |
| `+0x1c min_fragsize` | `0x1800` | `0x4800` |
| `+0x20 max_fragsize` | `0x1800` | `0x4800` |
| `+0x24 max_buffer` | `0xf000` | `0x2d000` |
| `+0x28 max_frags` | 10 | 10 |

Additional updates in `caps_table` for CarPlay voice and navigation channels (16 ms fragment geometry):

| Channel (`dev_id`, file offset) | Stock | Full | Reference in `caps_table` |
| --- | --- | --- | --- |
| `ann3_dio_ann` (`9`, `0xa6ef4`) | `16000 Hz` (`0x0008`), `frag=0x200`, `buf=0x1400` | `48000 Hz` (`0x0080`), `frag=0x600`, `buf=0x3c00` | `ann9_mirror_lnk` (`15`, `0xa7014`, CSD `#14`) |
| `ann4_dio_voice` (`10`, `0xa6f24`) | `16000 Hz` (`0x0008`), `frag=0x200`, `buf=0x1400` | `24000 Hz` (`0x1000`), `frag=0x300`, `buf=0x1e00` | `ann2_int_sds` (`8`, `0xa6ec4`, CSD `#66`) |
| `tel2_dio_phone` (`19`, `0xa70d4`) | `16000 Hz` (`0x0008`), `frag=0x200`, `buf=0x1400` | `24000 Hz` (`0x1000`), `frag=0x300`, `buf=0x1e00` | `ann2_int_sds` (`8`, `0xa6ec4`, 24 kHz Wideband) |

In `deva_mib2_aquire` at `0x563c8`, a helper call `0x8f2c8` is added: the active fragment for six voices becomes `0x4800`. Otherwise, the extended caps left the active fragment `0x1800`, resulting in three times slower playback.

In `deva_update_session_info_from_list` at `0x54a14`, the branch leads to helper `0x8d090`. This helper prefers live channels via timer `+0x11c`, voices `+0x10`, and fragment `+0x94`, and uses the record if the timer is absent. Helpers occupy the tails of diagnostic strings, which are pre-terminated with a null character. The [directory](evidence/binary-patches.json) contains each modified range and exact bytes.

```mermaid
flowchart LR
    accTitle: Audio track geometry alignment
    accDescr: Final caps define six channels at CSD creation. Later PCM opening and helper DMA maintain the same geometry.
    caps_record["Caps: 6 / 0x4800"] --> early_csd["Early CSD creation"]
    caps_record --> pcm_open["Later PCM opening"]
    pcm_open --> dma_helper["DMA: 0x4800"]
    early_csd --> consistent_output["Consistent output 5.1"]
    dma_helper --> consistent_output
```

## 🧪 Why intermediate variants did not work

In the saved slog, CSD-route attach occurred at `00:00:38`, while PCM 6ch opened only at `00:00:52`. The live-channel helper, given an early attach, naturally selected a stereo fallback. CSD copied `0x1800` from `0x4800` every 16 ms: 256 out of 768 frames, with an artifact at 62.5 Hz due to the correct sample clock.

The final record replicates the working geometry `mpl1_int_ent` upon attach. The old assertion that "raising minima would cause stereo to fail" has been refuted: QSA inserts channel conversion. Historical testing of the head unit from 2026-09-02 confirmed both discrete 5.1 and stereo with `AUDIO_SPATIAL=1` and `AUDIO_SPATIAL=0`. This is a saved result, not a new test after cleaning up the documentation.

## 📦 Reproduction and installation

```sh
python3 deploy/deva-ctrl-qc/build_final.py   deploy/deva-ctrl-qc/deva-ctrl-qc.so.stock /tmp/deva-ctrl-qc.so.patched
```

The unified builder uses [exact ranges](evidence/binary-patches.json), checks full input and output SHA, and prevents input overwrite. It reproduces the selected bytes without a lost intermediate `build/cave.bin`. Geometry and helpers are preserved; no new binary logic is added during this consolidation.

The installer runs `binpatch.py deva` against the unit’s audio driver and activates the staged result by rename. The new mapping takes effect when `io-audio` restarts. `gate_audio` enables multichannel processing when external amplifier coding and patched driver geometry are both present. Uninstall restores the original driver. [Installer](../../install_MoreIncredibleBash/mod/custom.sh)
