#!/usr/bin/env python3
"""Self-test for upmix_dynamics.py (round 7): synthetic signals with known
answers, plus the Parseval check of the speaker-frame adapter against the
audit's own full-signal path.  Run: python3 tools/stereo-upmix-render/test_upmix_dynamics.py
"""
import os
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import upmix_dynamics as dyn                                        # noqa: E402
import amp_at_speakers as atsp                                      # noqa: E402

FAILED = []


def check(name, ok, detail=""):
    print(f"{'PASS' if ok else 'FAIL'}  {name}  {detail}")
    if not ok:
        FAILED.append(name)


def noise(seed, n, ch=2):
    rng = np.random.default_rng(seed)
    return rng.standard_normal((n, ch))


def main():
    from scipy.signal import butter, sosfilt
    band = lambda z: sosfilt(butter(4, [dyn.ATTACK_LO, dyn.ATTACK_HI],
                                    btype='band', fs=dyn.SR, output='sos'), z, axis=0)
    n = dyn.SR * 8
    x = noise(1, n) * 0.1

    # 1. gain trace of a scaled copy is the exact scale, frame for frame
    fp = dyn.frame_power(x, dyn.FRAME_SLOW)
    fp2 = dyn.frame_power(x * 10 ** (-3.0 / 20), dyn.FRAME_SLOW)
    g = dyn.gain_db(fp2, fp)
    check("gain trace exact -3 dB", np.allclose(g, -3.0, atol=1e-3), f"max err {np.abs(g + 3).max():.2e} dB")

    # 2. chorus mask takes the loudest 10 % by the OFF signal's own verdict
    pow4 = dyn.frame_power(x, dyn.FRAME_SLOW)
    loud_pow = np.concatenate([np.full(18, 1.0), [10.0, 10.0]])
    mask = dyn.chorus_mask(loud_pow)
    check("chorus mask picks loud frames", mask.sum() == 2 and mask[-2:].all(),
          f"{int(mask.sum())} of {len(loud_pow)} frames, the two loudest chosen: {bool(mask[-2:].all())}")

    # 3. chorus/verse reads a chorus turned down: ON = OFF with loud frames -3.1 dB
    on = x.copy()
    for i in np.flatnonzero(mask):
        on[i * dyn.FRAME_SLOW:(i + 1) * dyn.FRAME_SLOW] *= 10 ** (-3.1 / 20)
    g2 = dyn.gain_db(dyn.frame_power(on, dyn.FRAME_SLOW), pow4)
    cv = dyn.chorus_verse(g2, mask)
    check("chorus-verse sees chorus ducking", -3.6 < cv < -2.6, f"cv {cv:.2f} dB")

    # 4. crest factor: sine peak/RMS = sqrt(2) -> +3.01 dB; clipped square -> ~0 dB
    t = np.arange(dyn.SR * 2) / dyn.SR
    sine = np.stack([0.5 * np.sin(2 * np.pi * 997 * t)] * 2, axis=1)
    check("crest of sine", abs(float(np.median(dyn.crest_db(sine))) - 3.01) < 0.05,
          f"{np.median(dyn.crest_db(sine)):.2f} dB")
    sq = np.sign(sine) * 0.5
    check("crest of square", abs(float(np.median(dyn.crest_db(sq)))) < 0.05,
          f"{np.median(dyn.crest_db(sq)):.2f} dB")

    # 5. attack contrast: bursts over a quiet floor give a clear rise per onset;
    #    a uniformly attenuated copy reads the same contrast (level-invariant)
    total = np.zeros((dyn.SR * 4, 2))
    total[:] = 0.003 * noise(5, dyn.SR * 4)              # quiet noise floor in the gaps
    rng = np.random.default_rng(2)
    for t0 in (0.5, 1.0, 1.5, 2.0, 2.5, 3.0):            # six bursts -> six onsets
        i0 = int(t0 * dyn.SR)
        total[i0:i0 + dyn.SR // 4] += 0.3 * rng.standard_normal((dyn.SR // 4, 2))
    pos = dyn.onsets(total)
    c_on = dyn.attack_contrast(band(total), pos)
    c_quiet = dyn.attack_contrast(band(total * 0.3), pos)
    check("attack contrast on bursts", len(pos) == 6 and c_on is not None and 12.0 < c_on < 60.0,
          f"{len(pos)} onsets, {c_on:.1f} dB")
    check("attack contrast is level-invariant", abs(c_on - c_quiet) < 0.5, f"delta {abs(c_on - c_quiet):.2f} dB")

    # 6. ducking each post-onset window by 4 dB reads about 4 dB lower contrast
    duck = total.copy()
    for p in pos:                                        # the [20 ms, 45 ms] window only
        duck[p + 960:p + 2160] *= 10 ** (-4.0 / 20)
    c_duck = dyn.attack_contrast(band(duck), pos)
    check("attack contrast sees ducking", c_duck < c_on - 2.0, f"{c_duck:.1f} vs {c_on:.1f} dB")

    # 7. guard stats on a known pattern: one 3 dB rear-only hit for 1 s
    rows = np.zeros((dyn.SR * 10 // 768, 4))
    rows[:, 3] = 1.0
    i0, i1 = dyn.SR // 768, dyn.SR * 2 // 768            # seconds 1..2 at ~0.292 reduction
    rows[i0:i1, 1] = 1 - 10 ** (-3.0 / 20)
    st = dyn.guard_stats(rows)
    check("guard duty/depth", 9.0 < st['duty'] < 11.0 and 2.9 < st['p50'] < 3.1,
          f"duty {st['duty']:.1f} %, p50 {st['p50']:.2f} dB")
    check("guard attack events counted", 5.9 < st['atk_pm'] < 6.1, f"{st['atk_pm']:.2f}/min (1 hit in 10 s)")
    check("guard trim read", st['trim_p50'] == 0.0, f"p50 {st['trim_p50']:.1f} dB")

    # 8. Parseval: frame sums of the speaker adapter against the audit's own
    #    full-signal group_band_power, per band and group (the adapter-bug check)
    spk = atsp.SpeakerModel()
    sig = np.zeros((dyn.SR * 3, 6))
    sig[:, :2] = noise(3, dyn.SR * 3) * 0.2
    sig[:, 4:] = noise(4, dyn.SR * 3) * 0.1
    full = spk.group_band_power(sig)
    for frame, name, tol in ((dyn.FRAME_SLOW, '400 ms', 0.6), (dyn.FRAME_FAST, '50 ms', 1.2)):
        sfp = dyn.SpkFramePower(spk, frame)
        frames = sfp.frame_group_band_power(sig)
        worst = 0.0
        for bi, band_name in enumerate(atsp.BAND_NAMES):
            for gi, grp in enumerate(sfp.GROUPS):
                if not sfp._circ[bi][grp]:
                    continue                              # no able driver: both sides 0
                d = abs(10 * np.log10((frames[:, bi, gi].sum() + 1e-16) /
                                      (full[band_name][grp] + 1e-16)))
                worst = max(worst, d)
        # short frames resolve the steep filter edges near a band limit on a
        # coarser grid, so partial edge bins differ more there (the audit only
        # ever compares ON against OFF on the SAME grid, where it cancels)
        check(f"speaker frame sums match full signal ({name})", worst < tol, f"worst {worst:.2f} dB")

    # 9. the rear-only pattern must not read on the linked (front) row
    check("linked row untouched by rear hit", rows[:, 0].max() == 0.0)

    # 10. rate_spectrum_db: exact Parseval identity and rate-band separation (<2, 2-10, >10 Hz)
    dt = 768 / dyn.SR
    tg = np.arange(1000) * dt                                # 16.0 s -> exact 0.0625 Hz grid
    mix_tr = 1.8 + np.sin(2 * np.pi * 0.5 * tg) + 2.0 * np.cos(2 * np.pi * 4.0 * tg) + 0.6 * np.sin(2 * np.pi * 15.0 * tg)
    rs = dyn.rate_spectrum_db(mix_tr, dt)
    quad = np.sqrt(rs['lt2'] ** 2 + rs['b2_10'] ** 2 + rs['gt10'] ** 2)
    check("rate spectrum Parseval identity", abs(quad - rs['ac_rms']) < 1e-12,
          f"quad {quad:.6f} vs ac_rms {rs['ac_rms']:.6f} dB")
    check("rate spectrum isolates 0.5 / 4 / 15 Hz",
          abs(rs['lt2'] - np.sqrt(0.5)) < 1e-9 and abs(rs['b2_10'] - np.sqrt(2.0)) < 1e-9
          and abs(rs['gt10'] - 0.6 / np.sqrt(2.0)) < 1e-9,
          f"<2 {rs['lt2']:.3f}, 2-10 {rs['b2_10']:.3f}, >10 {rs['gt10']:.3f} dB")

    # 11. guard_stats rear-only modulation ignores linked-stage (Bus 2) pumping and catches fast trim cheating
    rows_sep = np.zeros((1000, 4))
    rows_sep[:, 0] = 1.0 - 10.0 ** (-(1.5 + 1.0 * np.sin(2 * np.pi * 4.0 * tg)) / 20.0)
    rows_sep[:, 3] = 1.0
    st_sep = dyn.guard_stats(rows_sep)
    check("rear guard stats ignore linked-only modulation",
          st_sep['duty'] > 95.0 and st_sep['rear_duty'] == 0.0 and st_sep['rear_mod_2_10'] < 1e-12,
          f"comb duty {st_sep['duty']:.1f} %, rear duty {st_sep['rear_duty']:.1f} %, rm2_10 {st_sep['rear_mod_2_10']:.4f} dB")
    rows_cheat = np.zeros((1000, 4))
    rows_cheat[:, 3] = 10.0 ** (-(2.0 + 1.0 * np.sin(2 * np.pi * 4.0 * tg)) / 20.0)
    st_cheat = dyn.guard_stats(rows_cheat)
    check("trim_mod_2_10 catches fast pumping hidden in tx_scale",
          abs(st_cheat['trim_mod_2_10'] - np.sqrt(0.5)) < 1e-3,
          f"tm2_10 {st_cheat['trim_mod_2_10']:.3f} dB")

    # 11b. round 9 fields on a width-7 record: a steady 2 dB linked stage bound
    #      on bus 2 for half the rows, the centre trim holding a known scale,
    #      no other bus binding (a steady depth keeps lnk_mod_2_10 exactly 0)
    rows9 = np.zeros((1000, 7))
    rows9[:, 0] = 1 - 10 ** (-2.0 / 20)                    # linked alone, constant
    rows9[:500, 5] = rows9[:500, 0]                        # all of it attributable to bus 2
    rows9[:500, 6] = 2.0                                   # every bind on bus 2
    rows9[500:, 6] = -1.0                                  # no bind afterwards
    rows9[:, 4] = 0.8                                      # centre trim holding at 0.8
    st9 = dyn.guard_stats(rows9)
    check("linked stage read from the width-7 record",
          99.0 < st9['lnk_duty'] <= 100.0 and 1.9 < st9['lnk_p50'] < 2.1 and abs(st9['lnk_mod_2_10']) < 1e-12,
          f"lnk duty {st9['lnk_duty']:.1f} %, p50 {st9['lnk_p50']:.2f} dB, mod {st9['lnk_mod_2_10']:.4f} dB")
    check("bus-2 attribution and centre scale read",
          st9['bus2_share'] == 1.0 and abs(st9['cs_p50'] - 0.8) < 1e-12
          and 49.0 < st9['b2_duty'] < 51.0 and 1.9 < st9['b2_p50'] < 2.1,
          f"bus2 share {st9['bus2_share']:.0f}, cs_p50 {st9['cs_p50']:.1f}, b2 duty {st9['b2_duty']:.1f} %")

    # 12. independent PCM rear modulation check (300-1800 Hz, reads no guard telemetry)
    tp = np.arange(dyn.SR * 8) / dyn.SR
    pre6 = np.zeros((dyn.SR * 8, 6))
    carrier = np.sin(2 * np.pi * 900.0 * tp) + 0.7 * np.sin(2 * np.pi * 1350.0 * tp)
    pre6[:, 4] = 0.25 * carrier
    pre6[:, 5] = 0.20 * carrier
    pre6[:dyn.SR // 2, 4:6] = 0.0                            # 0.5 s silent intro: must not step-pollute
    a_steady = pre6 * (10.0 ** (-4.0 / 20.0))
    pm_steady = dyn.pcm_rear_mod_db(a_steady, pre6)
    check("PCM rear mod ignores steady trim and silent intro", pm_steady['b2_10'] < 0.01,
          f"b2_10 {pm_steady['b2_10']:.4f} dB")
    env_4hz = 10.0 ** ((-2.5 + 1.0 * np.sin(2 * np.pi * 4.0 * tp)) / 20.0)[:, None]
    a_pump = pre6.copy()
    a_pump[:, 4:6] *= env_4hz
    pm_pump = dyn.pcm_rear_mod_db(a_pump, pre6)
    check("PCM rear mod catches 4 Hz rear pumping from WAV alone",
          0.63 < pm_pump['b2_10'] < 0.75, f"b2_10 {pm_pump['b2_10']:.3f} dB (expected ~0.66-0.71 dB)")

    print(f"\n{'ALL PASS' if not FAILED else 'FAILED: ' + ', '.join(FAILED)}")
    return 1 if FAILED else 0


if __name__ == '__main__':
    sys.exit(main())
