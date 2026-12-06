# How the J525 produces the front height channels

_Reconstruction from firmware and calibration B01, October 31, 2026. The analysis used J525 8W0035465 software 0420 and a mathematical model. It did not include a live amplifier readout._

---

Front Height receives two processed signals from the first B-library. For library mode 5, the preparation looks as follows:

```text
Uleft  = S0 + 0.5011872053 × S2
Uright = S1 + 0.5011872053 × S2
```

This is a confirmed formula for three internal lines. **S0/S1/S2 cannot be unambiguously renamed to L/R/C:** the physical correspondence of MOST channels to the graph inputs is not proven. If such a correspondence is assumed as a hypothesis, it would result in "L + C at -6 dB" and "R + C at -6 dB" for further processing. The signals have undergone general input processing; this is not direct raw PCM mixing. Sources: [B-library modes and spectral branches](SHARC_B_PROCESSORS.md), [input graph and open questions](SHARC_DSP_BLOCKS.md).

## 🔗 Confirmed Chain

```mermaid
flowchart TB
  accTitle: Formation of Two Front Height Signals
  accDescr: Three internal lines are mixed into two, pass the main spectral branch and two-channel processing, then directed to four front height speakers. The spatial separator is in another branch.
  input_lanes["After general input processing: S0, S1, S2"]
  prep_pair["Mode 5: S0 + g S2; S1 + g S2"]
  fft_split["FFT 1024, step 512"]
  main_branch["Main: transient mask disabled in B01"]
  two_tail["Inverse transform, delays, EQ, all-pass"]
  finish_pair["Amplification, two-channel and overall EQ"]
  buses_pair["B6/B7 → buses 8/9 of the first mixer"]
  output_stage["Further processing and individual output filters"]
  drivers["Left: R220 + R276; Right: R221 + R277"]
  post_branch["Post: spatial separator → other B-outputs"]
  input_lanes --> prep_pair --> fft_split --> main_branch --> two_tail
  two_tail --> finish_pair --> buses_pair --> output_stage --> drivers
  fft_split --> post_branch
```

Wrapper `C4AD9 / 124DF3` takes graph `24,23,22` as S0/S1/S2. Table V850 `6EAA0` selects library mode 5 for 5.1/7.1 matrix banks and mode 2 for stereo. In mode 2, there are no additions to S2 as per the formula. The preparation for mode 5 is in `1315D3..131629`, with the coefficient being the general source word 43 (loader: 0.5, B01: 0.5011872053146362).

**The spatial separator is not a direct generator of Height.** Coherence selection, crossfeed, and level masking are in the post branch, which feeds the six-channel tail. Height takes the main → two-channel tail `132F86`. In the saved B01, the transient mask for this main branch is disabled, so the prepared spectra here pass without this mask. In the loader, the mask is enabled: it is not possible to transfer the B01 output to any configuration.

Two-channel tail: overall delay → delay of each side → gain → cascade EQ → nested all-pass → single all-pass → gain. Then finish applies inline gain, two-channel EQ, and overall eight-channel EQ/gain. All-pass filters change phase and temporal structure; this is not simply two copies with a fixed delay. The two sides in this tail are processed separately; a common S2 is added earlier.

Implementation sources: [spectral binding](../../tools/soundamp-virtual-cabin/amp_b_spectral_binding.py), [tail binding](../../tools/soundamp-virtual-cabin/amp_b_tail_binding.py), [two-channel tail](../../tools/soundamp-virtual-cabin/amp_b_decorrelator.py), [output processing](../../tools/soundamp-virtual-cabin/amp_b_output.py).

## 📍 Which Speakers Receive the Result

| Side | Branch B → Bus | Speaker | ODIS Output |
| --- | --- | --- | ---: |
| Left | B6 → 8 | R220, upper A-pillar tweeter | 4 |
| Left | B6 → 8 | R276, dashboard side midrange | 5 |
| Right | B7 → 9 | R221, upper A-pillar tweeter | 3 |
| Right | B7 → 9 | R277, dashboard side midrange | 6 |

ODIS is numbered starting from 1; B-lines and buses in the table are numbered starting from 0. Two speakers on each side have a common source but different output filters, gains, and delays. The full path after the first mixer includes C4D17, selectors, second mixer, and output stages. Source: [wiring and speaker table](J525_WIRING_AND_SPEAKERS.md).

## ⚙️ What Low, Medium, and High Change

API19 uses coordinates Off -100, Low -50, Medium 0, High 100. Besides other parameters B, it changes the parameters of the two-channel tail. Examples of saved calibrations from [B processors analysis](SHARC_B_PROCESSORS.md):

| Setting | Inline gain tail | Paired delay, B01 bank 1 | Paired delay, B01 bank 2 |
| --- | ---: | ---: | ---: |
| Low | 1.3 | 162 samples | 140 samples |
| Medium | 1.6 | 96 samples | 96 samples |
| High | 1.8 | 19 samples | 42 samples |

These are separate fields, not a full gain and not a full path delay. The B-calibration bank differs from the input matrix bank. Values also depend on applied controls and the order of API16/API20. In the first mixer row, "3D Off" Height is attenuated to approximately -99 dB, not strictly zeroed; the page conditionally depicts it as off.

## ⏱️ What is Known About Delay

With the established successful mode and completed callback wrappers, 1024 samples are added, and an additional 512 for the neutral FFT/OLA path. Together, this totals **1536 samples = 32 ms at 48 kHz**, before other delays and filters. This is not the measured sound arrival to the ear and is not a universal delay for any state B. Transitions, late callbacks, input path, tail, C4D17, and output stages require separate consideration.

On the `UP / B` modes page, the processed path remains as a conditional indicator. The explanation of the composition has been restored, but DSP audio sample processing has not been moved to the browser. The animation does not substitute 32 ms as the full delay.

## 🔬 Recheck

On 2026-10-31, 72 existing tests were passed: dispatch, spectral binding, tail binding, decorrelator, wrapper, pipeline, mode5 schedule. The tests include hashes of the original image, decoding of calling instructions, B01 parameters, and impulse behavior. They confirm the reconstruction of the code, not the settings of a specific working car.

```bash
PYTHONPATH=tools:tools/soundamp-virtual-cabin \
  tools/bo-cabin-anatomy/.venv/bin/python -m unittest \
  test_amp_b_dispatch_path test_amp_b_spectral_binding \
  test_amp_b_tail_binding test_amp_b_decorrelator \
  test_amp_b_wrapper test_amp_b_pipeline test_amp_b_mode5_schedule
```

To maintain compatibility with old test paths, the local link `output/r2/soundamp → ../../assets/soundamp` has been restored. Outstanding issues include physical correspondence of MOST to graph inputs, actual amplifier bank/controls/status, and the full delay of the selected working scenario.
