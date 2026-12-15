#!/usr/bin/env python3
"""Virtual Cabin 5.1.2 (clear_512) acoustic & electrical audit.

Runs the real C hook renderer (scene_render_hook --profile clear_512 --channels 8)
through the exact Cave-2 patched J525 5.1.2 AmpChain (16 speaker circuits) on:
  1. Controlled synthetic probes (dry snare/impulse, centred vocal harmonics,
     diffuse stereo pad, wide antiphase shimmer, mixed dry-hit + reverb tail)
  2. Real music corpus tracks (both loud and -16 dBFS normalized, Normal & Intense)

Measures:
  - J525 16-circuit electrical band balance (front, zone, centre, rear, height, sub, total vs OFF)
  - 3D Height quality:
      * vocal/centred bleed into TFL/TFR (dB below front)
      * dry transient/hit leakage into TFL/TFR (dB)
      * height attack-vs-sustain selectivity (dB: sustain/tail minus onset)
      * diffuse & antiphase elevation gain (dB)
      * bed-vs-height correlation: |corr(TFL, L)|, |corr(TFL, Ls)|, |corr(TFL, TFR)|
      * headroom at MMI 3D Low (0 dB) and 3D High (+6 dB): peak dBFS & clip count
  - Rear floor slap-echo metric:
      * 10-25 ms post-hit rear echo peak (dB re hit) on dry impulses
      * 2-5 ms pre-echo peak (dB re hit)
"""
from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
import tempfile
import wave
from pathlib import Path

import numpy as np
from scipy.signal import butter, sosfilt

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "soundamp-virtual-cabin"))
sys.path.insert(0, str(ROOT / "tools" / "stereo-upmix-render"))

from amp_dsp_chain import AmpChain, SR  # noqa: E402
import amp_at_speakers as atsp  # noqa: E402

MASK_DEFAULT = ROOT / "models/scene-masknet-v2/scene_masknet_v2.bin"
HEIGHT_CIRCUITS = (2, 3, 4, 5)  # R221 A-pillar R, R220 A-pillar L, R276 dash L, R277 dash R
FRONT_CIRCUITS = (0, 1, 12, 13)
CENTRE_CIRCUITS = (10, 11)
REAR_CIRCUITS = (6, 7, 8, 9)
SUB_CIRCUITS = (14, 15)


def db10(x: float, floor: float = 1e-18) -> float:
    return float(10.0 * np.log10(max(float(x), floor)))


def db20(x: float, floor: float = 1e-12) -> float:
    return float(20.0 * np.log10(max(float(x), floor)))


def write_wav_s16(path: Path, x: np.ndarray) -> None:
    x = np.asarray(x, dtype=np.float64)
    if x.ndim == 1:
        x = x[:, None]
    s16 = np.clip(np.rint(x * 32767.0), -32768, 32767).astype("<i2")
    with wave.open(str(path), "wb") as w:
        w.setnchannels(s16.shape[1])
        w.setsampwidth(2)
        w.setframerate(SR)
        w.writeframes(s16.tobytes())


def read_wav_f64(path: Path) -> np.ndarray:
    with wave.open(str(path), "rb") as w:
        ch = w.getnchannels()
        n = w.getnframes()
        raw = w.readframes(n)
    arr = np.frombuffer(raw, dtype="<i2").reshape(-1, ch)
    return arr.astype(np.float64) / 32768.0


def build_clear_512_chain(height_gain_lin: float = 1.0) -> AmpChain:
    """Exact Cave-2 patched J525 5.1.2 AmpChain (matching tools/patch_amp_512_swup.py)."""
    chain = AmpChain(row=0)
    M = chain.M.copy()
    floor = 10.0 ** (-99.0 / 20.0)
    # Cave 2: out <= 2 mutes in != out; out == 3 (Bus_LFE) untouched; out >= 4 mutes in <= 1
    for out_bus in range(8):
        if out_bus <= 2:
            for inp in range(6):
                if inp != out_bus:
                    M[out_bus, inp] = floor
        elif out_bus >= 4:
            M[out_bus, 0] = floor
            M[out_bus, 1] = floor
    chain.M = M
    chain.pair_b = np.zeros_like(chain.pair_b)
    chain.pair_b[8:10] = height_gain_lin
    return chain


def run_j525_512(pcm8: np.ndarray, chain: AmpChain) -> np.ndarray:
    fb = np.zeros((len(pcm8), 10), dtype=np.float64)
    fb[:, 8:10] = pcm8[:, 6:8]
    return chain.process(pcm8[:, :6], first_b=fb, capture_stages=False)["out"]


def render_c(
    renderer: Path,
    in_wav: Path,
    out_wav: Path,
    level: str,
    profile: str = "clear_512",
    channels: int = 8,
    mask_blob: Path = MASK_DEFAULT,
    extra_args: list[str] | None = None,
) -> None:
    cmd = [
        str(renderer),
        "--vehicle", "on",
        "--profile", profile,
        "--channels", str(channels),
        "--level", level,
        "--mask-blob", str(mask_blob),
    ]
    if extra_args:
        cmd.extend(extra_args)
    cmd.extend([str(in_wav), str(out_wav)])
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError(f"render failed ({r.returncode}): {' '.join(cmd)}\n{r.stderr}")


def bandpass(x: np.ndarray, lo: float, hi: float) -> np.ndarray:
    sos = butter(4, [lo, hi], btype="bandpass", fs=SR, output="sos")
    return sosfilt(sos, x, axis=0)


def max_abs_xcorr(a: np.ndarray, b: np.ndarray, max_lag: int = 960) -> float:
    """Normalized max |correlation| across lags [-max_lag, +max_lag] (default +-20 ms)."""
    a = a - np.mean(a)
    b = b - np.mean(b)
    na = float(np.sqrt(np.sum(a * a)))
    nb = float(np.sqrt(np.sum(b * b)))
    if na < 1e-12 or nb < 1e-12:
        return 0.0
    n = len(a)
    fft_n = 1 << int(np.ceil(np.log2(n + max_lag * 2 + 1)))
    fa = np.fft.rfft(a, fft_n)
    fb = np.fft.rfft(b, fft_n)
    cc = np.fft.irfft(fa * np.conj(fb), fft_n)
    pos = cc[: max_lag + 1]
    neg = cc[fft_n - max_lag :]
    return float(max(np.max(np.abs(pos)), np.max(np.abs(neg))) / (na * nb))


def make_synthetic_probes(seed: int = 42) -> dict[str, tuple[np.ndarray, dict]]:
    """Build deterministic 8-second stereo probes for 3D height & transient diagnostics."""
    rng = np.random.default_rng(seed)
    n = 8 * SR
    t = np.arange(n, dtype=np.float64) / SR
    probes: dict[str, tuple[np.ndarray, dict]] = {}

    # 1. Dry snare/click bursts on a quiet tonal bed (tests rear_floor slap-echo & height hit leakage)
    hit_times = [2.5, 3.5, 4.5, 5.5, 6.5]
    x_hits = np.zeros((n, 2), dtype=np.float64)
    # Soft harmonic chord bed (-28 dBFS) so rear_floor gate is active (just like a sparse verse!)
    bed = 0.03 * (np.sin(2 * np.pi * 220 * t) + 0.7 * np.sin(2 * np.pi * 330 * t) + 0.5 * np.sin(2 * np.pi * 440 * t))
    x_hits[:, 0] += bed
    x_hits[:, 1] += bed
    for ht in hit_times:
        i0 = int(ht * SR)
        m = int(0.015 * SR)
        env = np.exp(-np.arange(m) / (0.0025 * SR))
        burst = bandpass(rng.standard_normal((m, 1)), 500.0, 5000.0)[:, 0]
        burst = 0.55 * burst / (np.max(np.abs(burst)) + 1e-9) * env
        x_hits[i0 : i0 + m, 0] += burst
        x_hits[i0 : i0 + m, 1] += burst
    probes["dry_hits"] = (x_hits, {"hit_times": hit_times})

    # 2. Centred solo vocal-like harmonic formants (f0=180 Hz + vibrato + formants 700/1800/3200 Hz)
    f0 = 180.0 + 4.0 * np.sin(2 * np.pi * 5.2 * t)
    phase = 2 * np.pi * np.cumsum(f0) / SR
    voc = np.zeros(n, dtype=np.float64)
    for h in range(1, 22):
        fh = 180.0 * h
        formant = (
            1.0 * np.exp(-0.5 * ((fh - 700) / 180) ** 2)
            + 0.7 * np.exp(-0.5 * ((fh - 1800) / 260) ** 2)
            + 0.4 * np.exp(-0.5 * ((fh - 3200) / 350) ** 2)
            + 0.05
        )
        voc += formant * np.sin(h * phase)
    # Phrase envelope (on 2..4.5s, pause, on 5.2..7.5s)
    env_v = np.zeros(n)
    env_v[(t >= 1.5) & (t <= 4.5)] = 1.0
    env_v[(t >= 5.2) & (t <= 7.5)] = 1.0
    env_v = sosfilt(butter(2, 15.0, fs=SR, output="sos"), env_v)
    voc = 0.35 * voc / (np.max(np.abs(voc)) + 1e-9) * env_v
    probes["centre_vocal"] = (np.column_stack([voc, voc]), {})

    # 3. Diffuse stereo ambience / reverb pad (uncorrelated band-limited noise + lush stereo chorus)
    nL = bandpass(rng.standard_normal((n, 1)), 400.0, 10000.0)[:, 0]
    nR = bandpass(rng.standard_normal((n, 1)), 400.0, 10000.0)[:, 0]
    nL = 0.25 * nL / (np.max(np.abs(nL)) + 1e-9)
    nR = 0.25 * nR / (np.max(np.abs(nR)) + 1e-9)
    probes["diffuse_pad"] = (np.column_stack([nL, nR]), {})

    # 4. Wide antiphase stereo shimmer (tests that useful spatial ambience is NOT rejected)
    shimmer = bandpass(rng.standard_normal((n, 1)), 1200.0, 9000.0)[:, 0]
    shimmer = 0.22 * shimmer / (np.max(np.abs(shimmer)) + 1e-9)
    probes["antiphase_shimmer"] = (np.column_stack([shimmer, -shimmer]), {})

    # 5. Mixed dry transient hits + lush diffuse reverb tail (measures sustain-vs-onset selectivity)
    x_mix = np.zeros((n, 2), dtype=np.float64)
    tail_starts = []
    for ht in hit_times:
        i0 = int(ht * SR)
        m_hit = int(0.018 * SR)
        env_h = np.exp(-np.arange(m_hit) / (0.003 * SR))
        b = bandpass(rng.standard_normal((m_hit, 1)), 600.0, 6000.0)[:, 0]
        b = 0.55 * b / (np.max(np.abs(b)) + 1e-9) * env_h
        x_mix[i0 : i0 + m_hit, 0] += b
        x_mix[i0 : i0 + m_hit, 1] += b
        # Diffuse stereo reverb tail 40..450 ms after each hit
        i1 = i0 + int(0.040 * SR)
        m_tail = int(0.420 * SR)
        env_t = np.exp(-np.arange(m_tail) / (0.180 * SR)) * np.minimum(1.0, np.arange(m_tail) / (0.020 * SR))
        tL = bandpass(rng.standard_normal((m_tail, 1)), 600.0, 9000.0)[:, 0]
        tR = bandpass(rng.standard_normal((m_tail, 1)), 600.0, 9000.0)[:, 0]
        tL = 0.14 * tL / (np.max(np.abs(tL)) + 1e-9) * env_t
        tR = 0.14 * tR / (np.max(np.abs(tR)) + 1e-9) * env_t
        x_mix[i1 : i1 + m_tail, 0] += tL
        x_mix[i1 : i1 + m_tail, 1] += tR
        tail_starts.append((ht, ht + 0.060, ht + 0.350))
    probes["hit_plus_reverb"] = (x_mix, {"hit_times": hit_times, "tails": tail_starts})

    return probes


def evaluate_probes(
    renderer: Path,
    level: str,
    mask_blob: Path,
    extra_args: list[str] | None,
    chain_lo: AmpChain,
    chain_hi: AmpChain,
    lat: int,
) -> dict:
    probes = make_synthetic_probes()
    out_metrics = {}
    with tempfile.TemporaryDirectory(prefix="upmix512_probes_") as td:
        tdp = Path(td)
        for name, (x2, meta) in probes.items():
            in_w = tdp / f"{name}_in.wav"
            out_w = tdp / f"{name}_out.wav"
            write_wav_s16(in_w, x2)
            render_c(renderer, in_w, out_w, level, "clear_512", 8, mask_blob, extra_args)
            y8 = read_wav_f64(out_w)
            # Align output to input (drop initial latency frames)
            y8a = y8[lat:]
            x2a = x2[: len(y8a)]
            # Steady region after 2s settle
            s0 = 2 * SR
            ys = y8a[s0:]
            xs = x2a[s0:]
            j_lo = run_j525_512(ys, chain_lo)
            j_hi = run_j525_512(ys, chain_hi)

            e_in = float(np.mean(xs ** 2))
            e_front = float(np.mean(ys[:, [0, 1, 2]] ** 2))
            e_rear = float(np.mean(ys[:, [4, 5]] ** 2))
            e_ht = float(np.mean(ys[:, [6, 7]] ** 2))
            e_j_ht = float(np.mean(j_lo[:, HEIGHT_CIRCUITS] ** 2))
            e_j_fr = float(np.mean(j_lo[:, FRONT_CIRCUITS] ** 2))

            m = {
                "ht_vs_in_db": round(db10(e_ht / max(e_in, 1e-18)), 2),
                "ht_vs_front_db": round(db10(e_ht / max(e_front, 1e-18)), 2),
                "rear_vs_front_db": round(db10(e_rear / max(e_front, 1e-18)), 2),
                "j525_ht_vs_front_db": round(db10(e_j_ht / max(e_j_fr, 1e-18)), 2),
                "corr_tfl_l": round(max_abs_xcorr(ys[:, 6], ys[:, 0]), 3),
                "corr_tfl_ls": round(max_abs_xcorr(ys[:, 6], ys[:, 4]), 3),
                "corr_tfl_tfr": round(max_abs_xcorr(ys[:, 6], ys[:, 7]), 3),
                "j525_peak_3d_low_dbfs": round(db20(float(np.max(np.abs(j_lo)))), 2),
                "j525_peak_3d_high_dbfs": round(db20(float(np.max(np.abs(j_hi)))), 2),
                "j525_clips_3d_high": int(np.count_nonzero(np.abs(j_hi) > 1.0)),
            }

            if name == "dry_hits":
                # Measure rear slap-echo (10..25ms after hit), rear pre-echo (-5..-2ms), and height hit peak (0..25ms)
                slap_ratios = []
                preecho_ratios = []
                ht_hit_ratios = []
                for ht in meta["hit_times"]:
                    i0 = int(ht * SR)
                    hit_pk = float(np.max(np.abs(x2a[i0 : i0 + int(0.015 * SR)])))
                    if hit_pk < 1e-6:
                        continue
                    slap_pk = float(np.max(np.abs(y8a[i0 + int(0.010 * SR) : i0 + int(0.028 * SR), 4:6])))
                    pre_pk = float(np.max(np.abs(y8a[i0 - int(0.005 * SR) : i0 - int(0.002 * SR), 4:6])))
                    ht_pk = float(np.max(np.abs(y8a[i0 : i0 + int(0.025 * SR), 6:8])))
                    slap_ratios.append(db20(slap_pk / hit_pk))
                    preecho_ratios.append(db20(pre_pk / hit_pk))
                    ht_hit_ratios.append(db20(ht_pk / hit_pk))
                m["rear_slap_echo_db"] = round(float(np.median(slap_ratios)), 2)
                m["rear_preecho_db"] = round(float(np.median(preecho_ratios)), 2)
                m["ht_hit_peak_db"] = round(float(np.median(ht_hit_ratios)), 2)

            if name == "hit_plus_reverb":
                # Selectivity: height ratio during reverb tail (60..350ms) vs height ratio during hit (0..25ms)
                sel_dbs = []
                for ht, t1, t2 in meta["tails"]:
                    i0 = int(ht * SR)
                    i_hit_end = i0 + int(0.025 * SR)
                    i_t1 = int(t1 * SR)
                    i_t2 = int(t2 * SR)
                    r_hit = float(np.mean(y8a[i0:i_hit_end, 6:8] ** 2)) / max(float(np.mean(x2a[i0:i_hit_end] ** 2)), 1e-18)
                    r_tail = float(np.mean(y8a[i_t1:i_t2, 6:8] ** 2)) / max(float(np.mean(x2a[i_t1:i_t2] ** 2)), 1e-18)
                    sel_dbs.append(db10(r_tail / max(r_hit, 1e-18)))
                m["ht_tail_over_hit_selectivity_db"] = round(float(np.median(sel_dbs)), 2)

            out_metrics[name] = m
    return out_metrics


def evaluate_corpus_512(
    renderer: Path,
    corpus_dir: Path,
    songs: list[str],
    level: str,
    mask_blob: Path,
    extra_args: list[str] | None,
    chain_lo: AmpChain,
    chain_hi: AmpChain,
    lat: int,
    max_sec: float = 20.0,
) -> dict:
    """Evaluate real corpus songs through clear_512 8ch + patched J525 5.1.2 AmpChain."""
    rows = []
    with tempfile.TemporaryDirectory(prefix="upmix512_corpus_") as td:
        tdp = Path(td)
        for song in songs:
            src = corpus_dir / song
            if not src.exists():
                continue
            x2 = read_wav_f64(src)
            max_n = int(max_sec * SR)
            if len(x2) > max_n:
                # Take middle segment (avoid silent intros)
                mid = len(x2) // 2
                x2 = x2[mid - max_n // 2 : mid + max_n // 2]
            in_w = tdp / f"{song}_in.wav"
            on_w = tdp / f"{song}_on.wav"
            off_w = tdp / f"{song}_off.wav"
            write_wav_s16(in_w, x2)
            render_c(renderer, in_w, on_w, level, "clear_512", 8, mask_blob, extra_args)
            render_c(renderer, in_w, off_w, "off", "clear_512", 8, mask_blob, extra_args)

            y_on = read_wav_f64(on_w)[lat:]
            y_off = read_wav_f64(off_w)[lat:]
            n = min(len(y_on), len(y_off))
            # Skip first 2 s startup settle
            s0 = min(2 * SR, n // 4)
            y_on = y_on[s0:n]
            y_off = y_off[s0:n]

            j_on_lo = run_j525_512(y_on, chain_lo)
            j_on_hi = run_j525_512(y_on, chain_hi)
            j_off = run_j525_512(y_off, chain_lo)

            # Broad electrical power ratios at speakers (ON vs OFF)
            e_off_tot = float(np.mean(j_off ** 2))
            e_on_tot = float(np.mean(j_on_lo ** 2))
            e_off_fr = float(np.mean(j_off[:, FRONT_CIRCUITS] ** 2))
            e_on_zone = float(np.mean(j_on_lo[:, FRONT_CIRCUITS + CENTRE_CIRCUITS] ** 2))
            e_on_ht = float(np.mean(j_on_lo[:, HEIGHT_CIRCUITS] ** 2))
            e_on_rear = float(np.mean(j_on_lo[:, REAR_CIRCUITS] ** 2))

            # PCM height & decorrelation metrics
            c_tfl_l = max_abs_xcorr(y_on[:, 6], y_on[:, 0], max_lag=720)
            c_tfl_ls = max_abs_xcorr(y_on[:, 6], y_on[:, 4], max_lag=720)
            c_tfl_c = max_abs_xcorr(y_on[:, 6], y_on[:, 2], max_lag=720)
            c_tfl_tfr = max_abs_xcorr(y_on[:, 6], y_on[:, 7], max_lag=720)

            rows.append({
                "song": song,
                "spk_total_db": round(db10(e_on_tot / max(e_off_tot, 1e-18)), 2),
                "spk_zone_db": round(db10(e_on_zone / max(e_off_fr, 1e-18)), 2),
                "spk_ht_vs_zone_db": round(db10(e_on_ht / max(e_on_zone, 1e-18)), 2),
                "spk_ht_vs_rear_db": round(db10(e_on_ht / max(e_on_rear, 1e-18)), 2),
                "corr_tfl_l": round(c_tfl_l, 3),
                "corr_tfl_ls": round(c_tfl_ls, 3),
                "corr_tfl_c": round(c_tfl_c, 3),
                "corr_tfl_tfr": round(c_tfl_tfr, 3),
                "peak_3d_low_dbfs": round(db20(float(np.max(np.abs(j_on_lo)))), 2),
                "peak_3d_high_dbfs": round(db20(float(np.max(np.abs(j_on_hi)))), 2),
                "ht_peak_3d_low_dbfs": round(db20(float(np.max(np.abs(j_on_lo[:, HEIGHT_CIRCUITS])))), 2),
                "ht_peak_3d_high_dbfs": round(db20(float(np.max(np.abs(j_on_hi[:, HEIGHT_CIRCUITS])))), 2),
                "ht_clips_3d_high": int(np.count_nonzero(np.abs(j_on_hi[:, HEIGHT_CIRCUITS]) > 1.0)),
                "clips_3d_high": int(np.count_nonzero(np.abs(j_on_hi) > 1.0)),
            })

    summary = {}
    if rows:
        for k in ("spk_total_db", "spk_zone_db", "spk_ht_vs_zone_db", "spk_ht_vs_rear_db",
                  "corr_tfl_l", "corr_tfl_ls", "corr_tfl_c", "corr_tfl_tfr",
                  "ht_peak_3d_low_dbfs", "ht_peak_3d_high_dbfs"):
            vals = [r[k] for r in rows]
            summary[k] = {"median": round(float(np.median(vals)), 3), "min": round(min(vals), 3), "max": round(max(vals), 3)}
        summary["ht_clips_3d_high"] = sum(r["ht_clips_3d_high"] for r in rows)
    return {"rows": rows, "summary": summary}


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("renderer", type=Path)
    ap.add_argument("--corpus", type=Path, default=Path("/mnt/shared/datasets/upmix-audio/corpus_2026-11-14"))
    ap.add_argument("--songs", default="m02.wav,m04.wav,m11.wav,m14.wav,m17.wav,r01.wav,r02.wav")
    ap.add_argument("--levels", default="normal,intense")
    ap.add_argument("--lookahead", type=int, default=0)
    ap.add_argument("--mask-blob", type=Path, default=MASK_DEFAULT)
    ap.add_argument("--json", type=Path, default=None)
    args, extra = ap.parse_known_args()
    if extra and extra[0] == "--":
        extra = extra[1:]

    lat = 1024 + 512 * args.lookahead
    if args.lookahead > 0:
        extra = ["--lookahead", str(args.lookahead)] + extra

    chain_lo = build_clear_512_chain(1.0)
    chain_hi = build_clear_512_chain(10.0 ** (6.0 / 20.0))
    songs = [s.strip() for s in args.songs.split(",") if s.strip()]
    results = {}

    for level in [x.strip() for x in args.levels.split(",") if x.strip()]:
        p = evaluate_probes(args.renderer, level, args.mask_blob, extra, chain_lo, chain_hi, lat)
        c = evaluate_corpus_512(args.renderer, args.corpus, songs, level, args.mask_blob, extra, chain_lo, chain_hi, lat)
        results[level] = {"probes": p, "corpus": c}
        print(f"\n=== CLEAR_512 VIRTUAL CABIN AUDIT [{level.upper()}] ===")
        for pname, pm in p.items():
            print(f"  probe {pname:18s}: " + " ".join(f"{k}={v}" for k, v in pm.items()))
        print("  corpus summary:")
        for k, v in c["summary"].items():
            print(f"    {k:22s}: {v}")

    if args.json:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(json.dumps(results, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
