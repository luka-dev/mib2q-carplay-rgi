# Height isolation experiment

The Virtual Cabin now provides a reproducible offline comparison between a recovered B01 Height branch and a selective Height candidate. This compares electrical signals, not the sound at a listener's ears. It does not establish that the candidate sounds better.

## Comparison boundary

Both arms use the same input preparation, Height tail filters, all-pass processing, delays and amplifier output filters. The candidate adds a bounded spectral mask before the Height tail. All other first-B branches are zero in both arms. This is therefore an isolated Height experiment, not a comparison against complete stock 3D processing.

```mermaid
flowchart LR
    accTitle: Paired Height experiment
    accDescr: The same prepared input feeds a retained Height branch and a masked candidate. Both use identical tail and output filters. Other amplifier outputs remain equal.
    I[Prepared stereo spectra] --> A[Retained unity mask]
    I --> B[Coherence, balance and onset mask]
    A --> T1[Shared tail configuration]
    B --> T2[Shared tail configuration]
    T1 --> O1[16 amplifier outputs A]
    T2 --> O2[16 amplifier outputs B]
```

The candidate favours sustained, less coherent stereo content. It suppresses coherent content, one-sided sources and sudden attacks. Its frequency envelope rises from 350 to 800 Hz and falls from 9 to 12 kHz. Coherence smoothing is 80 ms, energy smoothing 150 ms and mask release 80 ms. There is no semantic or vocal separation.

The retained setup uses B01 bank 1, pointer updates `20:default` then `16:5`, settled Medium-like tail values and amplifier row 3. Input EQ bank 7 and the input mapping are explicit hypotheses. The complex block is identity, second B is zero and dynamic output limiters are disabled. This is not a captured live vehicle state or a complete control replay. See [the recovered Height route](FRONT_HEIGHT_RECONSTRUCTION.md) for evidence and remaining uncertainties.

## Material and results

Run directory: `output/height-lab-20261031-v1`.

Music source: `/Users/luka/Desktop/AUDI_2/upmix-data/scene_car_kit_2026-10-08/sources/album01.wav`, first 12 seconds at 48 kHz, followed by a one-second zero-input tail. Stereo is placed in L/R; other PCM6 inputs are zero. The production SCENE upmixer is not used here.

The synthetic probe contains six seconds of known mixed sources, followed by one second of tail. One mask is computed from the mixture and frozen for source attribution; individual stems do not receive independently fitted masks.

| Measurement | Candidate relative to retained |
|---|---:|
| Music, pooled four Height output RMS | −13.20 dB |
| Synthetic coherent centre | −20.78 dB |
| Synthetic hard-left lead | −20.28 dB |
| Synthetic diffuse noise | −4.79 dB |
| Synthetic independent attacks | −13.20 dB |
| Synthetic antiphase ambience | −18.31 dB |

The other 12 amplifier outputs are identical. Both full-output music renders peak at −7.51 dBFS, with no samples over full scale. The centre test is not recorded singing. The antiphase result exposes a weakness: coherent but useful spatial material is also rejected. Lower overall Height energy alone does not demonstrate improved clarity.

The listening page provides isolated two-channel Height bus previews with common gain, plus a secondary RMS-matched pair. In the secondary pair the candidate receives +18.00 dB, followed by a shared −1.03 dB attenuation. This is a diagnostic comparison, not a proposed Height level or perceptual loudness calibration. The bus and final four speaker outputs have different filtering, so their level differences need not match.

## Reproduce

Run from the repository root with the existing environment and retained calibration assets:

```sh
PYTHONPATH=tools:tools/soundamp-virtual-cabin tools/bo-cabin-anatomy/.venv/bin/python tools/soundamp-virtual-cabin/height_lab.py --input /Users/luka/Desktop/AUDI_2/upmix-data/scene_car_kit_2026-10-08/sources/album01.wav --seconds 12 --out output/height-lab-new
PYTHONPATH=tools:tools/soundamp-virtual-cabin tools/bo-cabin-anatomy/.venv/bin/python tools/soundamp-virtual-cabin/height_lab_review.py output/height-lab-new
PYTHONPATH=tools:tools/soundamp-virtual-cabin tools/bo-cabin-anatomy/.venv/bin/python -m unittest test_height_lab
python3 -m http.server 8877 --bind 127.0.0.1 --directory output/height-lab-new
```

Use a new output directory for each DSP run. `report.json` records parameters, source hashes, metrics and limitations; `review.json` records the secondary gain matching. FLOAT WAVs preserve all 16 electrical outputs. Stereo PCM24 previews are for inspecting Height content, not binaural listening.

Seven tests cover tail parity with the recovered reference, all-pass edge cases, the odd first-order filter record, 512-sample WOLA latency, mask behaviour, frozen-mask additivity, unchanged non-Height outputs and invalid mask rejection. Generated audio was checked for finite samples, rate, channel count and clipping; the RMS-matched pair differs by less than 0.000001 dB.

No measured cabin BRIR was used and no firmware was patched. Next validation should address antiphase ambience, include more music and known source stems, then use measured per-output cabin responses or an in-car comparison before judging perceived height or clarity.
