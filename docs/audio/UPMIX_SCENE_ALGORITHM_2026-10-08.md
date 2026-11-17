# SCENE stereo-to-surround algorithm

This reference describes the implemented SCENE renderer and fine mask net c. The filename is retained for existing source references; the original proposal and numbered implementation journal are in the [historical design paper](../archive/internal-reference-2026-10-29/audio/UPMIX_SCENE_ALGORITHM_2026-10-08.md).

SCENE is active on eligible stereo media in the six-channel path. MMI controls Off, Normal and Intense. It does not process discrete APAC 5.1 as stereo. Installation gates, settings and signal-chain order are defined in [Audio runtime](STEREO_TO_5_1_UPMIX.md); timing and benchmarking are in [Compute budget](UPMIX_COMPUTE_BUDGET.md).

## Engine contract

The engine accepts interleaved stereo float32 at 48 kHz and emits `L R C LFE Ls Rs`. Its LFE output is zero; the surrounding upmix backend supplies bass processing. C carries the centred lead vocal when the backend installs the mask net's vocal row (`scene_engine_set_vocal`: vocal posterior × L/R similarity × a 150–250 Hz high-pass, taken from the front mid with its power kept, also updating the 43 ms power-weighted 220–6000 Hz vocal posterior `voc_band`), and is zero otherwise; `centre_vocal` runs before zero-offset `bleed_cancel` so vocal energy moved to C is not subtracted anti-phase from `Ls/Rs`. This centre stage is not in the Python reference and is covered by `tests/scene_centre_test.c`. The separate discrete path preserves the source centre channel.

Analysis uses a sine window, 1024-point FFT and 256-sample hop. Paired real transforms implement stereo analysis and four-channel synthesis with three complex FFTs per hop. Front subtraction and rear signals are reconstructed by overlap-add; the front output is delayed input minus the reconstructed subtraction. The engine has 1024 samples of streaming delay, plus any configured pair delay. The hook's current rear delay is zero.

The C engine allocates no memory after initialization. The port contract uses float32 without fused multiply-add and compares function/stream fixtures against [scene_upmix.py](../../tools/stereo-upmix-render/scene_upmix.py). The header specifies intermediate tolerance `1e-4` relative and output error below −60 dB relative to reference RMS. These are comparison criteria, not a claim that a new fixture run occurred during this documentation review.

## Spatial statistics and stable places

For each frequency bin, the engine tracks left/right power and complex cross-power with exponential averages. The update coefficient is:

```text
alpha(tau) = 1 - exp(-hop / (sample_rate * tau))
stat_next  = stat + alpha * (observation - stat)
```

The implementation keeps separate 43 ms statistics for decomposition, 8 ms statistics for fast protection and 300 ms statistics for direction. Direction uses a bin's own averaged covariance; a single instantaneous stereo sample would make every bin appear rank one. ERB pooling supports stable pan estimation without assigning a neighbouring instrument's direction to a centred drum bin.

[scene_clusters.c](../../hook/audio/scene_clusters.c) maintains a 21-bin pan histogram, admits persistent off-centre places and fades departing places. Current defaults include a 3 s histogram time constant, 0.34 s selection interval, 1.5 s admission and up to three places. Membership and held pan/transfer values keep places from jumping with every FFT frame. A track-change reset fades places over 1.5 s and clears song memory; a stream reset clears the entire streaming state.

## Object extraction and transfer

The active unmix branch separates a place from the centre using a two-source model:

```text
[L; R] = [a_c; b_c] * s + [1; 1] / sqrt(2) * m
 a_c = sqrt((1 - p_c) / 2)
 b_c = sqrt((1 + p_c) / 2)
 det = a_c - b_c
 s   = (L - R) / det
```

Near the centre (`abs(det) <= 0.5`), the inverse becomes `det / (det² + lambda)` with `lambda = 0.05`. The extracted object's energy is capped at the bin's input energy. Exactly centred input (`L == R`) therefore gives zero extracted object for every place.

The object leaves the front at its original pan and enters the rear at the widened place pan. For transfer fraction `a`, the energy-conserving rear gain is:

```text
g_rear = sqrt(1 - (1 - a)^2)
```

Held membership, high-pass shape, protection and the startup/front-anchor gain bound the transfer. When the caller sets `place_commit > 0` (`1.0` on Intense, `0` after `scene_engine_init()` and on Normal so the standalone engine matches `scene_upmix.py`), admitted `w_hold` (`0.92 * smoothstep(w_hold, 0.08, 0.34)`) and moderate-pan `a_hold` (`smoothstep(a_hold, 0.15, 0.65)`) are blended upward before forming `a_r` / `a_f` so admitted places overcome the `front_floor = 0.20` membership dilution without breaking algebraic centre cancellation (`s = 0` when `L == R`). The non-unmix projection branch remains available in the standalone engine; it is not the hook's selected spatial mode.

## Semantic protection and instrument transfer

[scene_mask.c](../../hook/audio/scene_mask.c) analyses 2048 samples every 512 input frames. Features are left/right log power and cosine/sine interchannel phase. The network produces vocal, drum-core, bass and other posteriors on a 257-bin grid. Eligibility and protection rows are mapped to the renderer's frequency bins.

Protection attenuates transfer with `D = duck_depth * smoothed_protection`. The place (object) transfers use `min(1, duck_obj_ratio * D)`; `duck_obj_ratio` is 1 (no extra duck). A larger value keeps protected hard-panned sources in front, at the cost of the rear scene. Instrument eligibility is exponent-shaped and smoothed before applying it to the **remaining front signal**:

```text
re                 = sqrt(1 - (1 - a)^2) * eligibility
front_subtraction += (1 - sqrt(1 - re^2)) * (input - spatial_subtraction)
rear              += re * (input - spatial_subtraction)
```

The rear gain `g_rear = sqrt(1 - (1 - a)^2)` still excludes `eligibility` from its inner square root so weak eligibility is not amplified, while the front subtraction uses `1 - sqrt(1 - (g_rear * eligibility)^2)` because the unmasked front `(1 - eligibility) * R_f` and retained transferred front are collinear in phase; this keeps `(1 - front_sub_inst)^2 + re^2 = 1` across mid-eligibility bins instead of losing up to −1.3 dB around `eligibility = 0.5`. When `place_commit > 0` (Intense), smoothed eligibility `ei` is blended toward an off-centre committed target: `ei_sharp = 0.95 * smoothstep(ei, 0.24, 0.52)` gated by 43 ms power balance `bal = |PL - PR| / (PL + PR)` across `0.20..0.46` (pushing off-centre mid-eligibility instrument bins past the ~10 dB rear-over-front Haas precedence threshold) and multiplied by `1 - 0.68 * smoothstep(psi, 0.80, 0.95)` where `psi = 2 Re(C) / (PL + PR)` (tapering soft-mask leakage on coherent centred vocals and drums). Normal/Intense tuning, low-frequency exponent and front retention are applied by `spa_stereo_upmix_config_set_vehicle_scene()` and the live level setter, not inferred from the standalone engine's defaults.

The persistent mask worker supplies rows asynchronously. If no mask is installed, the engine disables semantic transfer and mask-based ducking and continues spatial rendering. A busy worker retains the last row. New-stream generations reject stale jobs/results. The synchronous provider-free path is used by standalone tools/fixtures and is the logged fallback if worker startup fails; it is not an `AUDIO_SCENE_MASK_SYNC` production environment switch.

## Ambience, wide pairs and front retention

The ambience path uses the residual orthogonal to the bin's averaged primary direction:

```text
u = b * L - a * exp(-i * theta) * R
```

Frequency shaping and a fixed phase table (`scene_phase_table`) produce the ambient rear pair. Above 550 Hz the table integrates a causal complementary group-delay walk over `[0, 2.5 ms]` (`tau_R(k) = 2.5 ms - tau_L(k)` across frequency bins, zero phase below 550 Hz) instead of a two-sided `±3 ms` walk; keeping group delay nonnegative and bounded to 2.5 ms confines overlap-add ringing after attacks (cutting rear pre-echo 2–5 ms before centred hits by ~10–11 dB) while maintaining `Ls/Rs` decorrelation and matching mono polarity below 550 Hz. The wide-pair path transfers eligible remaining stereo content using an ERB-group envelope measure, while protection limits vocal/bass/drum transfer. Zero-offset bleed cancellation runs after `centre_vocal()` and subtracts a shaped part (`bleed_cancel = 0.15` above `hp_hz`) of the post-centre remaining front `XL - subL` / `XR - subR` from `Ls/Rs`.

The front anchor prevents a sparse, wide mix from leaving the front too quiet. It tracks one-second sums for input `X`, full-transfer subtraction `S`, and their cross term, separately in three bands (`hp_hz`–600 Hz, 600–1900 Hz, 1900–6000 Hz), so a part entering one band does not move the places of another. A band 40 dB below the sum of the three is left open. The retained front energy is:

```text
E_front(a) = E_X - 2*a*R_XS + a^2*E_S
keep       = 10^(-front_keep_db / 10)
E_front(a) >= keep * E_X
```

The smaller quadratic root bounds the permitted transfer where the energy would cross the retention threshold. The bound is clamped to `[0,1]`, follows reductions over 0.3 s and recovers over 2 s. On Normal (`1.5 dB` front retention, `front_side_keep = 0`, `amb_uncold = 0`, `place_commit = 0`), it scales the transfer and ambience of its band together. On Intense (`4.5 dB` front retention, `front_side_keep = 0.50`, `amb_uncold = 1`, `place_commit = 1`), the ambient/air layer scales only with the startup ramp (not the band anchor), and where a bin gives up a larger fraction of its Side (`0.5 (subL - subR)` against `0.5 (L - R)`) than of its Mid, the Side fraction is bounded at `max(1 - front_side_keep, Mid fraction)`; the rear's transferred Side is scaled by the ratio of the constant-power gains of the two fractions. A part that leaves whole gives up Mid and Side alike and is not bounded, so a hard-panned place leaves no inverted residue in the opposite front channel.

## Backend and output boundaries

The surrounding [stereo_upmix.c](../../hook/audio/stereo_upmix.c) owns wet/dry control, LFE, rear dynamics (including a −80 to −70 dBFS 5 ms silence gate on decay tail lift), the Intense time-domain delayed/all-pass rear floor (`spa_upmix_rear_floor`, default 10 dB, 0 = off, `AUDIO_UPMIX_REAR_FLOOR_DB`), cabin protection (modeled J525 post-`C4B4F`/`C4ED3` speaker-circuit limits `[model]` with `< 65 Hz` sub excursion from `_lfe_bus_lr`, pure `Ls/Rs` rail inside `held[1]`, bus-2 phantom-centre spillover `held[2]`, and slow `tx_scale` / `centre_scale` trims; `kCabinRearShare = 1` so the rear absorbs modeled rear-circuit overloads and `tx_scale` trims only what exceeds modeled rear headroom) and conversion to the native output layout. Full Off delays dry L/R, zeros the synthesized extra channels and skips the network. LFE steering uses bass/drum posteriors; it is not part of `scene_engine_frame()`.

In the buffered float32 path (`spa_stereo_upmix_process_gain_f32`), SCENE and the mask net run on unscaled decoded float32, then per-frame SoundCheck programme gain is applied **before** `spa_upmix_cabin_guard()` so positive SoundCheck gains are bounded by the guard before final S32 quantisation. SoundCheck is owner-confirmed working, and its positive gain is also capped from metadata headroom. See [SoundCheck](STEREO_TO_5_1_UPMIX.md#-soundcheck-and-output-order) for the precise metadata contract.

## Implementation and evidence

| Source | Responsibility |
| --- | --- |
| [scene_engine.h](../../hook/audio/scene_engine.h) / [scene_engine.c](../../hook/audio/scene_engine.c) | State, defaults, per-bin processing, FFT/overlap-add and stream API |
| [scene_clusters.c](../../hook/audio/scene_clusters.c) | Place admission, membership, fading and memory |
| [scene_mask.h](../../hook/audio/scene_mask.h) / [scene_mask.c](../../hook/audio/scene_mask.c) | Blob format, features and inference |
| [scene_mask_worker.c](../../hook/audio/scene_mask_worker.c) | Bounded async jobs/results and generations |
| [audio_hook.c](../../hook/audio/audio_hook.c) | Production configuration, worker lifecycle and AirPlay latency |
| [scene_port_fixtures.py](../../tools/stereo-upmix-render/scene_port_fixtures.py) | Python reference fixtures |
| [scene_mask_fixtures.py](../../tools/stereo-upmix-render/scene_mask_fixtures.py) | Mask reference fixtures |
| [upmix_placement_testbed.py](../../tools/stereo-upmix-render/upmix_placement_testbed.py) | Known-source least-squares placement test bed and self-test |

The historical paper retains alternative derivations, listening comparisons and dated port measurements. Its stage numbers cited in source comments are historical references, not pending implementation tasks.
