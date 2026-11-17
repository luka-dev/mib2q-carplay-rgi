#!/usr/bin/env python3
"""Self-test for tools/stereo-upmix-render/upmix_placement_testbed.py.

Verifies:
  1. COLA STFT/iSTFT round-trip and exact time-domain partition sum(y_hat) + r == y6;
  2. Accuracy of the per-bin overlapping-block LS projection on a synthetic
     nonlinear + per-bin phase-scrambled + 15 ms delayed ground-truth 6ch router,
     including honest reporting of an injected orthogonal residual;
  3. Real C renderer OFF bypass yields ~0 rear share and < 0.05 % LS residual;
  4. Real C renderer NORMAL and INTENSE produce finite metrics and protect centre voice.
"""
from __future__ import annotations

import math
import os
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import amp_at_speakers as atsp          # noqa: E402
import upmix_placement_testbed as tb    # noqa: E402

FAILS = []


def check(name: str, ok: bool, detail: str = "") -> None:
    print(f"{'PASS' if ok else 'FAIL'}  {name}" + (f"  ({detail})" if detail else ""))
    if not ok:
        FAILS.append(name)


def main() -> int:
    spk_model = atsp.SpeakerModel()

    # 1. Exact COLA STFT round-trip
    rng = np.random.default_rng(42)
    x_test = rng.standard_normal((48000 * 3, 6)) * 0.1
    x_rec = tb.istft_multi(tb.stft_multi(x_test), len(x_test))
    err_db = 10.0 * math.log10(float(np.sum((x_rec - x_test) ** 2)) / float(np.sum(x_test ** 2)))
    check("COLA STFT/iSTFT round-trip < -250 dB", err_db < -250.0, f"{err_db:.1f} dB")

    # 2. Known ground-truth nonlinear + phase-scrambled + orthogonal-residual routing
    sc = tb.build_synthetic_scenes(duration_s=8.0)[0]
    n = len(sc.stems[0].audio)
    y6 = np.zeros((n, 6), dtype=np.float64)

    # Protected stems (voice, drums, bass) stay 100 % in front (voice half to C)
    voc = sc.stems[0].audio
    drm = sc.stems[1].audio
    bas = sc.stems[2].audio
    gtr = sc.stems[3].audio   # guitar_L: decisively behind (f=0.20, r=sqrt(1-0.04)=0.9798 -> pcm_rear=0.96)
    key = sc.stems[4].audio   # keys_R: soft transfer (f=0.893, r=0.45 -> pcm_rear=0.202, atk_bus10 ~ 0)
    bed = sc.stems[6].audio   # room_pad: per-bin random phase to Ls/Rs

    y6[:, 0:2] += 0.5 * voc + drm + bas + 0.20 * gtr + 0.893 * key + 0.40 * bed
    y6[:, 2] += math.sqrt(0.75) * 0.5 * (voc[:, 0] + voc[:, 1]) * math.sqrt(2.0)
    y6[:, 4:6] += 0.9798 * gtr + 0.45 * key

    # Scramble room_pad phase per bin (mimicking scene_phase_table) + add 15 ms floor copy of key
    B_stft = tb.stft_multi(bed)
    ph_l = np.exp(1j * rng.uniform(-math.pi, math.pi, size=(1, B_stft.shape[1])))
    ph_r = np.exp(1j * rng.uniform(-math.pi, math.pi, size=(1, B_stft.shape[1])))
    bed_rear = tb.istft_multi(np.stack([B_stft[:, :, 0] * ph_l, B_stft[:, :, 1] * ph_r], axis=2), n)
    y6[:, 4:6] += 0.85 * bed_rear
    y6[720:, 4:6] += 0.12 * key[:-720]

    # Inject a known independent noise signal on Ls/Rs at ~12 % of rear energy
    ortho_raw = tb.butter_band(rng.standard_normal((n, 2)), 300.0, 6000.0)
    rear_clean_e = float(np.sum(y6[:, 4:6] ** 2))
    ortho = ortho_raw * math.sqrt(0.12 * rear_clean_e / float(np.sum(ortho_raw ** 2)))
    y6[:, 4:6] += ortho

    # Pad LAT zeros at front to match scene_render_hook framing
    y6_padded = np.vstack([np.zeros((tb.LAT, 6)), y6])
    ev = tb.evaluate_scene_output(sc, y6_padded, spk_model, include_floor_tap=True)

    check("partition identity sum(y_hat) + residual == y6", ev["ls"]["time_recon_err_db"] < -250.0,
          f"{ev['ls']['time_recon_err_db']:.1f} dB")
    check("protected voice stays in front (pcm_rear < 0.02)", ev["stems"]["voice"]["pcm_rear"] < 0.02,
          f"got {ev['stems']['voice']['pcm_rear']:.4f}")
    check("protected drums stay in front (pcm_rear < 0.02)", ev["stems"]["drums"]["pcm_rear"] < 0.02,
          f"got {ev['stems']['drums']['pcm_rear']:.4f}")
    check("decisive guitar_L recovered near true 0.96 pcm_rear & high atk_bus10",
          abs(ev["stems"]["guitar_L"]["pcm_rear"] - 0.96) < 0.04 and ev["stems"]["guitar_L"]["atk_bus10"] > 0.85,
          f"pcm={ev['stems']['guitar_L']['pcm_rear']:.3f}, atk_bus10={ev['stems']['guitar_L']['atk_bus10']:.3f}")
    check("soft keys_R recovered near ~0.22 pcm_rear & low atk_bus10 (< 0.10)",
          0.16 < ev["stems"]["keys_R"]["pcm_rear"] < 0.28 and ev["stems"]["keys_R"]["atk_bus10"] < 0.10,
          f"pcm={ev['stems']['keys_R']['pcm_rear']:.3f}, atk_bus10={ev['stems']['keys_R']['atk_bus10']:.3f}")
    check("phase-scrambled room_pad captured by per-bin LS (pcm_rear > 0.72)",
          ev["stems"]["room_pad"]["pcm_rear"] > 0.72,
          f"pcm={ev['stems']['room_pad']['pcm_rear']:.3f}")
    check("injected orthogonal noise reported honestly in rear residual (7%..15%)",
          7.0 <= ev["ls"]["res_rear_pct"] <= 15.0,
          f"res_rear={ev['ls']['res_rear_pct']:.2f}%")

    # 3. End-to-end check through real C renderer (OFF, NORMAL, INTENSE) on 8 s synthetic scene
    res = tb.run_suite(corpus_dir=None, levels=("off", "normal", "intense"), duration_s=8.0)
    off_s = tb.summarise_level(res["off"])
    nrm_s = tb.summarise_level(res["normal"])
    int_s = tb.summarise_level(res["intense"])

    check("real renderer OFF bypass: zero rear share & < 0.05 % LS residual",
          off_s["panned_pcm_rear"] < 1e-6 and off_s["prot_pcm_rear_max"] < 1e-6 and off_s["res_total_pct_mean"] < 0.05,
          f"panned={off_s['panned_pcm_rear']:.2e}, res={off_s['res_total_pct_mean']:.4f}%")
    check("real renderer NORMAL & INTENSE: finite metrics & protected voice in front",
          not math.isnan(nrm_s["panned_pcm_rear"])
          and int_s["panned_pcm_rear"] >= nrm_s["panned_pcm_rear"]
          and int_s["prot_pcm_rear_mean"] < 0.15,
          f"norm panned={nrm_s['panned_pcm_rear']:.3f}, int panned={int_s['panned_pcm_rear']:.3f}, prot={int_s['prot_pcm_rear_mean']:.3f}")

    if FAILS:
        print(f"\nFAILED ({len(FAILS)}): {', '.join(FAILS)}")
        return 1
    print("\nALL PLACEMENT TESTBED CHECKS PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
