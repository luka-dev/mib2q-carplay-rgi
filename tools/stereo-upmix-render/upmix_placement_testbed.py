#!/usr/bin/env python3
"""Known-source placement test bed for the SCENE 5.1 upmix (Round 6).

Evaluates source placement without external multitrack datasets by building
deterministic stereo mixes whose individual stems s_k(t) are known sample-for-
sample (two structured synthetic band arrangements plus two recombined mixes
built from filtered, panned excerpts of different corpus songs), rendering the
sum through the real C hook renderer with the shipped mask net, and estimating
where each source went via per-bin, overlapping-block complex least-squares
projection onto the known sources.

Reported per source (evaluated after the 2 s startup settle):
  - pcm_rear:   E_rear / (E_front + E_rear) in 160-16000 Hz (front = L,R,C; rear = Ls,Rs)
  - own_rear:   independent non-LS check in STFT cells owned >= +10 dB by that source
  - spk_rear:   rear / (zone + rear) through amp_at_speakers.SpeakerModel [model]
  - atk_bus10:  share of attack energy where J525 rear-door bus >= front+centre bus + 10 dB
                (the historical "clearly behind" precedence metric) [model]
  - atk_spk10:  share of attack energy where J525 rear speaker circuits >= front-zone + 10 dB [model]
  - rear_std:   53 ms frame-to-frame std of the source's rear share (anti-gating/chatter check)
  - rear_var:   53 ms frame-to-frame variance of the source's rear share

Reported per scene:
  - LS unexplained residual % (front, rear, total) and inter-stem cross-term %
  - Verse (2-12 s) vs chorus (12-23.5 s) rear dBFS, rear-front dB, and verse rear envelope std

Machine-load compliant: sequential single-worker renders (no process pools),
temporary audio in a transient directory (< 40 MB, deleted on exit).
"""
from __future__ import annotations

import argparse
import json
import math
import os
import subprocess
import sys
import tempfile
import wave
from dataclasses import dataclass
from typing import Dict, List, Optional, Sequence, Tuple

import numpy as np
from scipy.signal import butter, sosfilt

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", ".."))
sys.path.insert(0, HERE)
import amp_at_speakers as atsp  # noqa: E402

SR = 48000
LAT = 1024                  # scene_render_hook FIFO latency in frames
N_FFT = 1024                # matches scene_engine STFT grid (46.875 Hz bins)
HOP = 256                   # 5.333 ms hop (exact COLA with sine window)
BLOCK_HOPS = 64             # 0.341 s LS block (64 complex samples = 128 real DOF/bin)
BLOCK_STRIDE = 32           # 50 % overlap with Hann blending across blocks
FLOOR_DELAY_HOPS = 3        # ~16 ms (captures 15 ms = 720-sample Intense rear floor)
SETTLE_S = 2.0
VERSE_RANGE_S = (2.0, 12.0)
CHORUS_RANGE_S = (12.0, 23.5)
DEFAULT_CORPUS = os.path.expanduser("~/Desktop/AUDI_2/upmix-data/corpus_2026-11-14")
DEFAULT_BLOB = os.path.join(REPO, "models", "scene-masknet-v2", "scene_masknet_v2.bin")


@dataclass
class StemSpec:
    name: str
    role: str               # 'protected' | 'panned' | 'bed'
    pan: float              # -1.0 (L) .. +1.0 (R); 0.0 for centred/wide
    rank1: bool             # True if stereo stem is a constant-power pan of 1 mono signal
    audio: np.ndarray       # shape (N, 2), float64


@dataclass
class SceneSpec:
    name: str
    kind: str               # 'synthetic' | 'corpus'
    duration_s: float
    stems: List[StemSpec]


def pan_mono(mono: np.ndarray, p: float) -> np.ndarray:
    """Constant-power stereo pan in [-1, +1] -> shape (N, 2)."""
    ang = (float(p) + 1.0) * (math.pi * 0.25)
    c, s = math.cos(ang), math.sin(ang)
    return np.column_stack([mono * c, mono * s])


def butter_band(x: np.ndarray, lo_hz: Optional[float], hi_hz: Optional[float], order: int = 4) -> np.ndarray:
    nyq = 0.5 * SR
    if lo_hz and hi_hz:
        sos = butter(order, [lo_hz / nyq, min(hi_hz / nyq, 0.98)], btype="bandpass", output="sos")
    elif lo_hz:
        sos = butter(order, lo_hz / nyq, btype="highpass", output="sos")
    elif hi_hz:
        sos = butter(order, min(hi_hz / nyq, 0.98), btype="lowpass", output="sos")
    else:
        return x.copy()
    return sosfilt(sos, x, axis=0)


def smooth_gate(n: int, intervals_s: Sequence[Tuple[float, float, float]], ramp_ms: float = 25.0) -> np.ndarray:
    """Piecewise gain envelope [(t0, t1, gain), ...] with raised-cosine ramps."""
    env = np.zeros(n, dtype=np.float64)
    for t0, t1, g in intervals_s:
        i0 = max(0, int(round(t0 * SR)))
        i1 = min(n, int(round(t1 * SR)))
        if i1 > i0:
            env[i0:i1] = g
    k = max(4, int(round(ramp_ms * 1e-3 * SR)))
    win = 0.5 - 0.5 * np.cos(2.0 * np.pi * np.arange(k) / k)
    win /= win.sum()
    return np.convolve(env, win, mode="same")


# ---------------------------------------------------------------------------
# Synthetic stem generators (deterministic PRNG per scene)
# ---------------------------------------------------------------------------

def _synth_voice(n: int, rng: np.random.Generator, notes_hz: Sequence[float], rate_hz: float) -> np.ndarray:
    out = np.zeros(n, dtype=np.float64)
    step = int(round(SR / rate_hz))
    vowels = ((520.0, 1480.0, 2480.0), (380.0, 2050.0, 2850.0), (660.0, 1180.0, 2550.0))
    for idx, st in enumerate(range(int(0.4 * SR), n - step, step)):
        if idx % 7 in (5, 6):  # natural phrase breath pause
            continue
        m = min(step - int(0.03 * SR), n - st)
        if m <= 256:
            continue
        t = np.arange(m, dtype=np.float64) / SR
        f0 = notes_hz[idx % len(notes_hz)]
        f_inst = f0 * (1.0 + 0.022 * np.sin(2.0 * np.pi * 5.4 * t) * np.minimum(1.0, t / 0.18)
                       - 0.015 * np.exp(-t * 14.0))
        ph = 2.0 * np.pi * np.cumsum(f_inst) / SR
        glot = np.zeros(m, dtype=np.float64)
        for h in range(1, 26):
            if h * f0 >= 5200.0:
                break
            glot += np.sin(h * ph) / (h ** 1.15)
        env = np.minimum(1.0, t / 0.025) * np.minimum(1.0, (m / SR - t) / 0.055)
        # Brief consonant onset noise
        cons = rng.standard_normal(m) * np.exp(-t / 0.012) * 0.18
        syl = (glot + cons) * env
        S = np.fft.rfft(syl)
        fq = np.fft.rfftfreq(m, 1.0 / SR)
        vw = vowels[idx % len(vowels)]
        resp = sum(1.0 / (1.0 + ((fq - fc) / bw) ** 2) for fc, bw in zip(vw, (85.0, 115.0, 160.0)))
        out[st:st + m] += np.fft.irfft(S * resp, n=m)
    out = butter_band(out, 210.0, 4800.0)
    return out / (np.sqrt(np.mean(out ** 2)) + 1e-12)


def _synth_drums(n: int, rng: np.random.Generator, bpm: float) -> np.ndarray:
    """Stereo centered kick/snare + slight (+0.06) closed hi-hat."""
    beat = SR * 60.0 / bpm
    kick_snare = np.zeros(n, dtype=np.float64)
    hat = np.zeros(n, dtype=np.float64)
    n_beats = int((n - SR * 0.3) / beat)
    for b in range(n_beats):
        st = int(round(b * beat))
        # Kick on beats 0, 2 and syncopated 2.5 every second bar
        kick_offsets = [0.0] if (b % 2 == 1) else [0.0]
        if b % 4 == 2:
            kick_offsets.append(0.5 * beat)
        if b % 2 == 0:
            for ko in kick_offsets:
                k0 = st + int(round(ko))
                mk = min(int(0.18 * SR), n - k0)
                if mk > 64:
                    tk = np.arange(mk) / SR
                    fk = 54.0 + 95.0 * np.exp(-tk / 0.018)
                    pk = 2.0 * np.pi * np.cumsum(fk) / SR
                    kick_snare[k0:k0 + mk] += 0.95 * np.sin(pk) * np.exp(-tk / 0.065)
        else:
            # Snare on backbeats 1, 3
            ms = min(int(0.16 * SR), n - st)
            if ms > 64:
                ts = np.arange(ms) / SR
                body = 0.55 * np.sin(2.0 * np.pi * 188.0 * ts) * np.exp(-ts / 0.032)
                snap = 0.65 * butter_band(rng.standard_normal(ms), 850.0, 5800.0) * np.exp(-ts / 0.042)
                kick_snare[st:st + ms] += body + snap
        # Eighth-note closed hat
        for sub in (0.0, 0.5):
            h0 = st + int(round(sub * beat))
            mh = min(int(0.045 * SR), n - h0)
            if mh > 32:
                th = np.arange(mh) / SR
                vel = 0.22 if sub == 0.0 else 0.14
                hat[h0:h0 + mh] += vel * rng.standard_normal(mh) * np.exp(-th / 0.011)
    hat = butter_band(hat, 5800.0, 11500.0)
    st_mix = pan_mono(kick_snare, 0.0) + pan_mono(hat, 0.06)
    rms = np.sqrt(np.mean(np.sum(st_mix ** 2, axis=1))) + 1e-12
    return st_mix / rms


def _synth_bass(n: int, notes_hz: Sequence[float], bpm: float) -> np.ndarray:
    out = np.zeros(n, dtype=np.float64)
    step = int(round(SR * 60.0 / bpm / 2.0))  # eighth notes
    for idx, st in enumerate(range(0, n - step, step)):
        m = min(step, n - st)
        t = np.arange(m) / SR
        f0 = notes_hz[(idx // 2) % len(notes_hz)]
        ph = 2.0 * np.pi * f0 * t
        sig = np.sin(ph) + 0.48 * np.sin(2.0 * ph) + 0.22 * np.sin(3.0 * ph) + 0.10 * np.sin(4.0 * ph)
        env = np.minimum(1.0, t / 0.008) * np.exp(-t / 0.22) * np.minimum(1.0, (m / SR - t) / 0.012)
        out[st:st + m] += sig * env
    out = butter_band(out, 42.0, 410.0)
    return out / (np.sqrt(np.mean(out ** 2)) + 1e-12)


def _synth_pluck(n: int, notes_hz: Sequence[float], step_s: float, decay_s: float,
                 lo_hz: float, hi_hz: float, bright: float = 0.78, skip_mod: Tuple[int, Sequence[int]] = (8, ())) -> np.ndarray:
    out = np.zeros(n, dtype=np.float64)
    step = int(round(step_s * SR))
    mod, skips = skip_mod
    for idx, st in enumerate(range(int(0.15 * SR), n - step, step)):
        if mod > 0 and (idx % mod) in skips:
            continue
        m = min(int(round(step_s * 1.6 * SR)), n - st)
        t = np.arange(m) / SR
        f0 = notes_hz[idx % len(notes_hz)]
        sig = np.zeros(m, dtype=np.float64)
        for h in range(1, 18):
            fh = h * f0
            if fh >= hi_hz:
                break
            sig += (bright ** (h - 1)) * np.sin(2.0 * np.pi * fh * t + 0.31 * h) * np.exp(-t * (1.0 + 0.28 * h) / decay_s)
        env = np.minimum(1.0, t / 0.0035) * np.minimum(1.0, (m / SR - t) / 0.015)
        out[st:st + m] += sig * env
    out = butter_band(out, lo_hz, hi_hz)
    return out / (np.sqrt(np.mean(out ** 2)) + 1e-12)


def _synth_chord_stabs(n: int, chords: Sequence[Sequence[float]], period_s: float,
                       dur_s: float, lo_hz: float, hi_hz: float) -> np.ndarray:
    out = np.zeros(n, dtype=np.float64)
    step = int(round(period_s * SR))
    m_nom = int(round(dur_s * SR))
    for idx, st in enumerate(range(int(0.32 * SR), n - 512, step)):
        m = min(m_nom, n - st)
        t = np.arange(m) / SR
        ch = chords[idx % len(chords)]
        sig = np.zeros(m, dtype=np.float64)
        for f0 in ch:
            for h, w in ((1, 1.0), (2, 0.55), (3, 0.30), (4, 0.16), (5, 0.08)):
                if h * f0 < hi_hz:
                    sig += w * np.sin(2.0 * np.pi * h * f0 * t) * np.exp(-t * (0.9 + 0.22 * h) / dur_s)
        env = np.minimum(1.0, t / 0.009) * np.minimum(1.0, (m / SR - t) / 0.03)
        out[st:st + m] += sig * env
    out = butter_band(out, lo_hz, hi_hz)
    return out / (np.sqrt(np.mean(out ** 2)) + 1e-12)


def _synth_wide_pad(n: int, rng: np.random.Generator, freqs: Sequence[float]) -> np.ndarray:
    t = np.arange(n) / SR
    l = np.zeros(n, dtype=np.float64)
    r = np.zeros(n, dtype=np.float64)
    for k, f0 in enumerate(freqs):
        l += np.sin(2.0 * np.pi * (f0 - 0.65) * t + 0.7 * k) + 0.35 * np.sin(2.0 * np.pi * (2 * f0 + 0.9) * t)
        r += np.sin(2.0 * np.pi * (f0 + 0.65) * t + 1.9 * k) + 0.35 * np.sin(2.0 * np.pi * (2 * f0 - 0.9) * t)
    # Add gentle diffuse room air so L/R coherence is low
    nl = butter_band(rng.standard_normal(n), 300.0, 3600.0) * 0.25
    nr = butter_band(rng.standard_normal(n), 300.0, 3600.0) * 0.25
    pad = np.column_stack([butter_band(l, 260.0, 3400.0) + nl, butter_band(r, 260.0, 3400.0) + nr])
    rms = np.sqrt(np.mean(np.sum(pad ** 2, axis=1))) + 1e-12
    return pad / rms


def _normalise_scene(stems: List[StemSpec], target_peak: float = 0.84) -> List[StemSpec]:
    mix = sum(s.audio for s in stems)
    pk = float(np.max(np.abs(mix))) + 1e-12
    scale = target_peak / pk
    for s in stems:
        s.audio = (s.audio * scale).astype(np.float64)
    return stems


def build_synthetic_scenes(duration_s: float = 24.0) -> List[SceneSpec]:
    n = int(round(duration_s * SR))
    scenes: List[SceneSpec] = []

    # Scene 1: structured pop/rock band with verse (2-12 s) -> chorus (12-24 s)
    rng1 = np.random.default_rng(6001)
    voice1 = pan_mono(_synth_voice(n, rng1, (196.0, 220.0, 246.9, 261.6, 220.0, 196.0), 3.1), 0.0) * 0.24
    drums1 = _synth_drums(n, rng1, bpm=116.0) * 0.24
    bass1 = pan_mono(_synth_bass(n, (65.4, 82.4, 73.4, 98.0), bpm=116.0), 0.0) * 0.22
    gtr_env = smooth_gate(n, [(0.0, 12.0, 0.72), (12.0, duration_s, 1.0)], ramp_ms=40.0)
    gtr1 = pan_mono(
        _synth_pluck(n, (329.6, 392.0, 493.9, 587.3, 493.9, 392.0), 0.26, 0.20, 280.0, 4600.0,
                     bright=0.80, skip_mod=(6, (4,))),
        -0.78,
    ) * (0.20 * gtr_env[:, None])
    keys1 = pan_mono(
        _synth_chord_stabs(n, ((261.6, 329.6, 392.0), (293.7, 369.9, 440.0),
                               (329.6, 415.3, 493.9), (246.9, 329.6, 392.0)),
                           0.78, 0.34, 340.0, 3900.0),
        +0.68,
    ) * 0.17
    lead_env = smooth_gate(n, [(12.0, duration_s, 1.0)], ramp_ms=50.0)
    lead1 = pan_mono(
        _synth_pluck(n, (659.3, 784.0, 880.0, 987.8, 880.0, 784.0), 0.21, 0.16, 680.0, 6200.0,
                     bright=0.72, skip_mod=(8, (3, 7))),
        -0.52,
    ) * (0.16 * lead_env[:, None])
    bed1 = _synth_wide_pad(n, rng1, (261.6, 329.6, 392.0)) * 0.075

    stems1 = _normalise_scene([
        StemSpec("voice", "protected", 0.0, True, voice1),
        StemSpec("drums", "protected", 0.0, False, drums1),
        StemSpec("bass", "protected", 0.0, True, bass1),
        StemSpec("guitar_L", "panned", -0.78, True, gtr1),
        StemSpec("keys_R", "panned", +0.68, True, keys1),
        StemSpec("lead_L2", "panned", -0.52, True, lead1),
        StemSpec("room_pad", "bed", 0.0, False, bed1),
    ])
    scenes.append(SceneSpec("synth_band", "synthetic", duration_s, stems1))

    # Scene 2: dry tight funk arrangement (no wide pad; tests bare object/inst stability)
    rng2 = np.random.default_rng(6002)
    voice2 = pan_mono(_synth_voice(n, rng2, (220.0, 261.6, 293.7, 329.6, 293.7, 246.9), 2.8), 0.0) * 0.24
    drums2 = _synth_drums(n, rng2, bpm=104.0) * 0.25
    bass2 = pan_mono(_synth_bass(n, (55.0, 73.4, 82.4, 65.4), bpm=104.0), 0.0) * 0.22
    clav2 = pan_mono(
        _synth_pluck(n, (369.9, 440.0, 554.4, 659.3, 493.9), 0.22, 0.14, 330.0, 5200.0,
                     bright=0.84, skip_mod=(5, (3,))),
        +0.82,
    ) * 0.19
    horn_env = smooth_gate(n, [(2.0, 12.0, 0.35), (12.0, duration_s, 1.0)], ramp_ms=45.0)
    horn2 = pan_mono(
        _synth_chord_stabs(n, ((329.6, 415.3, 493.9), (369.9, 440.0, 554.4), (293.7, 369.9, 440.0)),
                           0.92, 0.38, 360.0, 4300.0),
        -0.64,
    ) * (0.18 * horn_env[:, None])
    mallet2 = pan_mono(
        _synth_pluck(n, (587.3, 659.3, 784.0, 987.8), 0.31, 0.22, 540.0, 5800.0,
                     bright=0.70, skip_mod=(7, (5, 6))),
        +0.48,
    ) * 0.15

    stems2 = _normalise_scene([
        StemSpec("voice", "protected", 0.0, True, voice2),
        StemSpec("drums", "protected", 0.0, False, drums2),
        StemSpec("bass", "protected", 0.0, True, bass2),
        StemSpec("clav_R", "panned", +0.82, True, clav2),
        StemSpec("horn_L", "panned", -0.64, True, horn2),
        StemSpec("mallet_R2", "panned", +0.48, True, mallet2),
    ])
    scenes.append(SceneSpec("synth_dry_funk", "synthetic", duration_s, stems2))
    return scenes


# ---------------------------------------------------------------------------
# Recombined real-corpus scenes (exact ground-truth stems from distinct songs)
# ---------------------------------------------------------------------------

def _read_excerpt(corpus_dir: str, tag: str, start_s: float, duration_s: float) -> np.ndarray:
    path = os.path.join(corpus_dir, f"{tag}.wav")
    n_want = int(round(duration_s * SR))
    with wave.open(path, "rb") as w:
        sr = w.getframerate()
        assert sr == SR, (path, sr)
        total = w.getnframes()
        i0 = min(max(0, int(round(start_s * SR))), max(0, total - n_want))
        w.setpos(i0)
        raw = w.readframes(n_want)
    x = np.frombuffer(raw, "<i2").reshape(-1, 2).astype(np.float64) / 32768.0
    if len(x) < n_want:
        x = np.pad(x, ((0, n_want - len(x)), (0, 0)))
    # Smooth 20 ms fade-in/out to prevent splice clicks
    k = int(0.02 * SR)
    ramp = 0.5 - 0.5 * np.cos(np.pi * np.arange(k) / k)
    x[:k] *= ramp[:, None]
    x[-k:] *= ramp[::-1, None]
    return x


def _unit_rms(x: np.ndarray) -> np.ndarray:
    if x.ndim == 1:
        return x / (np.sqrt(np.mean(x ** 2)) + 1e-12)
    return x / (np.sqrt(np.mean(np.sum(x ** 2, axis=1))) + 1e-12)


def _transient_emphasise(mono: np.ndarray) -> np.ndarray:
    """Emphasise percussive attacks so a real drum excerpt stays transient-led."""
    sq = mono ** 2
    # Fast (4 ms) vs slow (65 ms) envelope ratio
    a_f = 1.0 - math.exp(-1.0 / (0.004 * SR))
    a_s = 1.0 - math.exp(-1.0 / (0.065 * SR))
    ef = sosfilt(np.array([[a_f, 0.0, 0.0, 1.0, -(1.0 - a_f), 0.0]]), sq)
    es = sosfilt(np.array([[a_s, 0.0, 0.0, 1.0, -(1.0 - a_s), 0.0]]), sq)
    gate = np.clip((ef / (es + 1e-9) - 0.85) / 1.8, 0.12, 1.0)
    return mono * gate


def build_corpus_scenes(corpus_dir: str, duration_s: float = 24.0) -> List[SceneSpec]:
    req = ("m01", "m02", "m04", "m10", "m12", "m16", "m17", "m18", "m19", "m20", "r02")
    if not corpus_dir or not all(os.path.exists(os.path.join(corpus_dir, f"{t}.wav")) for t in req):
        return []
    n = int(round(duration_s * SR))
    scenes: List[SceneSpec] = []

    # Scene 3: vocal/beat centre + acoustic guitar L, strings R, synth lead L2
    voc3_raw = _read_excerpt(corpus_dir, "m12", 4.0, duration_s).mean(axis=1)
    voc3 = pan_mono(_unit_rms(butter_band(voc3_raw, 250.0, 5000.0)), 0.0) * 0.24

    drm3_raw = _read_excerpt(corpus_dir, "m18", 60.0, duration_s).mean(axis=1)
    drm3 = pan_mono(_unit_rms(_transient_emphasise(butter_band(drm3_raw, 58.0, 8500.0))), 0.0) * 0.22

    bas3_raw = _read_excerpt(corpus_dir, "m02", 8.0, duration_s).mean(axis=1)
    bas3 = pan_mono(_unit_rms(butter_band(bas3_raw, 42.0, 185.0)), 0.0) * 0.22

    # m10 acoustic guitar intro (0.5..18.5 s) + clean crossfaded repeat to avoid 20 s vocals
    g_part = _read_excerpt(corpus_dir, "m10", 0.6, 17.5)[:, 0]
    xf = int(0.25 * SR)
    tail = g_part[:n - len(g_part) + xf].copy()
    w_xf = np.linspace(0.0, 1.0, xf)
    gtr3_mono = np.concatenate([
        g_part[:-xf],
        g_part[-xf:] * (1.0 - w_xf) + tail[:xf] * w_xf,
        tail[xf:],
    ])[:n]
    gtr3 = pan_mono(_unit_rms(butter_band(gtr3_mono, 250.0, 6000.0)), -0.80) * 0.20

    str3_mono = _read_excerpt(corpus_dir, "m01", 5.0, duration_s).mean(axis=1)
    str3 = pan_mono(_unit_rms(butter_band(str3_mono, 300.0, 6200.0)), +0.72) * 0.18

    syn3_env = smooth_gate(n, [(0.0, 12.0, 0.25), (12.0, duration_s, 1.0)], ramp_ms=50.0)
    syn3_mono = _read_excerpt(corpus_dir, "m20", 42.0, duration_s)[:, 0]
    syn3 = pan_mono(_unit_rms(butter_band(syn3_mono, 450.0, 7200.0)), -0.52) * (0.17 * syn3_env[:, None])

    amb3_raw = _read_excerpt(corpus_dir, "m01", 32.0, duration_s)
    amb3_side = 0.5 * (amb3_raw[:, 0] - amb3_raw[:, 1])
    amb3_flt = _unit_rms(butter_band(amb3_side, 280.0, 4400.0))
    # Decorrelate R relative to L with a 7 ms shift so it is natural diffuse room, not pure anti-phase
    amb3 = np.column_stack([amb3_flt, np.roll(amb3_flt, int(0.007 * SR))]) * 0.075

    stems3 = _normalise_scene([
        StemSpec("voice", "protected", 0.0, True, voc3),
        StemSpec("drums", "protected", 0.0, True, drm3),
        StemSpec("bass", "protected", 0.0, True, bas3),
        StemSpec("ac_gtr_L", "panned", -0.80, True, gtr3),
        StemSpec("strings_R", "panned", +0.72, True, str3),
        StemSpec("synth_L2", "panned", -0.52, True, syn3),
        StemSpec("amb_bed", "bed", 0.0, False, amb3),
    ])
    scenes.append(SceneSpec("corpus_pop_stage", "corpus", duration_s, stems3))

    # Scene 4: rock/synth stage covering soft (m16) + mid (m17) + high (m19) net eligibilities
    voc4_raw = _read_excerpt(corpus_dir, "m02", 26.0, duration_s).mean(axis=1)
    voc4 = pan_mono(_unit_rms(butter_band(voc4_raw, 260.0, 4900.0)), 0.0) * 0.24

    drm4_raw = _read_excerpt(corpus_dir, "r02", 34.0, duration_s).mean(axis=1)
    drm4 = pan_mono(_unit_rms(_transient_emphasise(butter_band(drm4_raw, 60.0, 8200.0))), 0.0) * 0.22

    bas4_raw = _read_excerpt(corpus_dir, "m04", 10.0, duration_s).mean(axis=1)
    bas4 = pan_mono(_unit_rms(butter_band(bas4_raw, 42.0, 180.0)), 0.0) * 0.22

    riff4_mono = _read_excerpt(corpus_dir, "m19", 10.0, duration_s)[:, 0]
    riff4 = pan_mono(_unit_rms(butter_band(riff4_mono, 280.0, 6200.0)), +0.78) * 0.19

    keys4_mono = _read_excerpt(corpus_dir, "m16", 38.0, duration_s)[:, 1]
    keys4 = pan_mono(_unit_rms(butter_band(keys4_mono, 300.0, 5400.0)), -0.68) * 0.18

    lead4_env = smooth_gate(n, [(0.0, 12.0, 0.20), (12.0, duration_s, 1.0)], ramp_ms=50.0)
    lead4_mono = _read_excerpt(corpus_dir, "m17", 64.0, duration_s)[:, 0]
    lead4 = pan_mono(_unit_rms(butter_band(lead4_mono, 440.0, 6800.0)), +0.50) * (0.17 * lead4_env[:, None])

    stems4 = _normalise_scene([
        StemSpec("voice", "protected", 0.0, True, voc4),
        StemSpec("drums", "protected", 0.0, True, drm4),
        StemSpec("bass", "protected", 0.0, True, bas4),
        StemSpec("riff_gtr_R", "panned", +0.78, True, riff4),
        StemSpec("lounge_keys_L", "panned", -0.68, True, keys4),
        StemSpec("scratch_lead_R2", "panned", +0.50, True, lead4),
    ])
    scenes.append(SceneSpec("corpus_rock_synth", "corpus", duration_s, stems4))
    return scenes


# ---------------------------------------------------------------------------
# STFT & per-bin overlapping-block least-squares source projection
# ---------------------------------------------------------------------------

def _sine_win(n_fft: int = N_FFT) -> np.ndarray:
    return np.sin(np.pi * (np.arange(n_fft, dtype=np.float64) + 0.5) / n_fft)


def stft_multi(x: np.ndarray, n_fft: int = N_FFT, hop: int = HOP) -> np.ndarray:
    """x: (N, C) -> (T, F, C) complex128 with zero-padded COLA framing."""
    win = _sine_win(n_fft)[:, None]
    pad_l = n_fft - hop
    pad_r = n_fft
    xp = np.pad(x, ((pad_l, pad_r), (0, 0)))
    n_frames = 1 + (len(xp) - n_fft) // hop
    idx = np.arange(n_frames)[:, None] * hop + np.arange(n_fft)[None, :]
    frames = xp[idx] * win[None, :, :]  # (T, n_fft, C)
    return np.fft.rfft(frames, axis=1)


def istft_multi(Y: np.ndarray, n_samples: int, n_fft: int = N_FFT, hop: int = HOP) -> np.ndarray:
    """Exact COLA inverse of stft_multi -> (n_samples, C)."""
    win = _sine_win(n_fft)[:, None]
    pad_l = n_fft - hop
    t_frames, _, n_ch = Y.shape
    frames = np.fft.irfft(Y, n=n_fft, axis=1) * (0.5 * win[None, :, :])
    total_len = (t_frames - 1) * hop + n_fft
    out = np.zeros((total_len, n_ch), dtype=np.float64)
    for t in range(t_frames):
        i0 = t * hop
        out[i0:i0 + n_fft] += frames[t]
    return out[pad_l:pad_l + n_samples]


def project_sources_ls(
    stems: Sequence[StemSpec],
    y6: np.ndarray,
    block_hops: int = BLOCK_HOPS,
    stride_hops: int = BLOCK_STRIDE,
    include_floor_tap: bool = True,
) -> Tuple[np.ndarray, np.ndarray, Dict[str, float]]:
    """Decompose y6 (N, 6) into y_hat (K, N, 6) + residual (N, 6) via batched
    per-bin, overlapping-block complex least squares onto the known stems.

    At every STFT cell (t, f), sum_k Y_hat[k, t, f, c] + R[t, f, c] == Y[t, f, c]
    identically, so after linear COLA inverse STFT:
        sum_k y_hat[k] + residual == y6   (to machine precision).
    """
    n = len(y6)
    k_stems = len(stems)
    Y = stft_multi(y6)                              # (T, F, 6)
    S = [stft_multi(s.audio[:n]) for s in stems]    # list of (T, F, 2)
    t_tot, n_bins, _ = Y.shape
    f_cnt = n_bins - 1                              # bins 1..n_bins-1

    # Build direct basis columns per stem (1 column for rank-1 panned, 2 orthogonalised later for stereo)
    direct_cols: List[np.ndarray] = []              # each (T, f_cnt)
    direct_owners: List[int] = []
    delay_cols: List[np.ndarray] = []               # each (T, f_cnt)
    delay_owners: List[int] = []

    for k, sp in enumerate(stems):
        Sk = S[k][:, 1:, :]                         # (T, f_cnt, 2)
        if sp.rank1:
            ang = (float(sp.pan) + 1.0) * (math.pi * 0.25)
            u = math.cos(ang) * Sk[:, :, 0] + math.sin(ang) * Sk[:, :, 1]
            direct_cols.append(u)
            direct_owners.append(k)
            if include_floor_tap:
                ud = np.zeros_like(u)
                ud[FLOOR_DELAY_HOPS:] = u[:-FLOOR_DELAY_HOPS]
                delay_cols.append(ud)
                delay_owners.append(k)
        else:
            # Mid/Side orthogonal basis (L+R, L-R) for stereo stems
            m_col = (Sk[:, :, 0] + Sk[:, :, 1]) * math.sqrt(0.5)
            s_col = (Sk[:, :, 0] - Sk[:, :, 1]) * math.sqrt(0.5)
            direct_cols.extend([m_col, s_col])
            direct_owners.extend([k, k])
            if include_floor_tap:
                md = np.zeros_like(m_col)
                md[FLOOR_DELAY_HOPS:] = m_col[:-FLOOR_DELAY_HOPS]
                delay_cols.append(md)
                delay_owners.append(k)

    D_mat = np.stack(direct_cols, axis=2)           # (T, f_cnt, Pf)
    pf = D_mat.shape[2]
    owners_f_arr = np.array(direct_owners, dtype=np.int32)
    has_delay = bool(delay_cols)
    if has_delay:
        Del_mat = np.stack(delay_cols, axis=2)      # (T, f_cnt, Pd)
        owners_r_arr = np.array(direct_owners + delay_owners, dtype=np.int32)
    else:
        Del_mat = None
        owners_r_arr = owners_f_arr

    S_pow = np.stack([np.sum(np.abs(S[k][:, 1:, :]) ** 2, axis=2) for k in range(k_stems)], axis=2)  # (T, f_cnt, K)

    starts = list(range(0, max(1, t_tot - block_hops + 1), stride_hops))
    if not starts or starts[-1] + block_hops < t_tot:
        starts.append(max(0, t_tot - block_hops))
    starts = sorted(set(starts))
    b_win = 0.5 - 0.5 * np.cos(2.0 * np.pi * (np.arange(block_hops) + 0.5) / block_hops)

    Y_hat_acc = np.zeros((k_stems, t_tot, n_bins, 6), dtype=np.complex128)
    w_acc = np.zeros(t_tot, dtype=np.float64)
    eye_f = 1e-7 * np.eye(pf, dtype=np.complex128)[None, :, :]
    pr = pf + (Del_mat.shape[2] if Del_mat is not None else 0)
    eye_r = 1e-7 * np.eye(pr, dtype=np.complex128)[None, :, :]

    for t0 in starts:
        t1 = min(t_tot, t0 + block_hops)
        blen = t1 - t0
        bw = b_win[:blen] if len(starts) > 1 else np.ones(blen, dtype=np.float64)
        w_acc[t0:t1] += bw

        # Active mask per (bin, stem): stem energy >= 1e-3 of strongest stem in (block, bin)
        eb = np.sum(S_pow[t0:t1], axis=0)                           # (f_cnt, K)
        emax = np.max(eb, axis=1, keepdims=True)                    # (f_cnt, 1)
        act_stem = (eb >= 1e-3 * emax) & (emax > 1e-18)             # (f_cnt, K)

        # Normalise active columns per bin; zero inactive columns so ridge gives exact 0 beta
        Af = D_mat[t0:t1].copy()                                    # (blen, f_cnt, Pf)
        nrm_f = np.sqrt(np.sum(np.abs(Af) ** 2, axis=0))            # (f_cnt, Pf)
        mask_f = act_stem[:, owners_f_arr] & (nrm_f > 1e-12)        # (f_cnt, Pf)
        Af = np.where(mask_f[None, :, :], Af / np.maximum(nrm_f[None, :, :], 1e-15), 0.0)

        # Batched normal equations across all f_cnt bins for front/centre (channels 0..3)
        Gf = np.einsum("tfp,tfq->fpq", Af.conj(), Af, optimize=True) + eye_f
        Yf_blk = Y[t0:t1, 1:, :4]                                   # (blen, f_cnt, 4)
        rhs_f = np.einsum("tfp,tfc->fpc", Af.conj(), Yf_blk, optimize=True)
        Bf = np.linalg.solve(Gf, rhs_f)                             # (f_cnt, Pf, 4)
        wAf = bw[:, None, None] * Af                                # (blen, f_cnt, Pf)
        for col_idx, k in enumerate(direct_owners):
            Y_hat_acc[k, t0:t1, 1:, :4] += wAf[:, :, col_idx:col_idx + 1] * Bf[None, :, col_idx, :]

        # Rear channels (4, 5)
        if Del_mat is not None and t0 >= FLOOR_DELAY_HOPS and pr * 3 <= blen:
            Ad = Del_mat[t0:t1].copy()
            nrm_d = np.sqrt(np.sum(np.abs(Ad) ** 2, axis=0))
            mask_d = act_stem[:, delay_owners] & (nrm_d > 1e-12)
            Ad = np.where(mask_d[None, :, :], Ad / np.maximum(nrm_d[None, :, :], 1e-15), 0.0)
            Ar = np.concatenate([Af, Ad], axis=2)                   # (blen, f_cnt, Pr)
            Gr = np.einsum("tfp,tfq->fpq", Ar.conj(), Ar, optimize=True) + eye_r
            Yr_blk = Y[t0:t1, 1:, 4:6]
            rhs_r = np.einsum("tfp,tfc->fpc", Ar.conj(), Yr_blk, optimize=True)
            Br = np.linalg.solve(Gr, rhs_r)                         # (f_cnt, Pr, 2)
            wAr = bw[:, None, None] * Ar
            for col_idx, k in enumerate(owners_r_arr):
                Y_hat_acc[k, t0:t1, 1:, 4:6] += wAr[:, :, col_idx:col_idx + 1] * Br[None, :, col_idx, :]
        else:
            Yr_blk = Y[t0:t1, 1:, 4:6]
            rhs_r = np.einsum("tfp,tfc->fpc", Af.conj(), Yr_blk, optimize=True)
            Br = np.linalg.solve(Gf, rhs_r)
            for col_idx, k in enumerate(direct_owners):
                Y_hat_acc[k, t0:t1, 1:, 4:6] += wAf[:, :, col_idx:col_idx + 1] * Br[None, :, col_idx, :]

    w_safe = np.maximum(w_acc, 1e-12)[None, :, None, None]
    Y_hat = Y_hat_acc / w_safe

    # Reconstruct time-domain 6-channel waveforms per stem; residual is exact complement
    y_hat = np.zeros((k_stems, n, 6), dtype=np.float64)
    for k in range(k_stems):
        y_hat[k] = istft_multi(Y_hat[k], n)
    y_sum = np.sum(y_hat, axis=0)
    residual = y6 - y_sum

    # Evaluate residual & cross-terms in 160-16000 Hz over the settled window
    i_settle = min(n // 2, int(round(SETTLE_S * SR)))
    freqs = np.fft.rfftfreq(N_FFT, 1.0 / SR)
    band_sel = (freqs >= 160.0) & (freqs < 16000.0)
    t_settle = i_settle // HOP
    Y_eval = Y[t_settle:, band_sel, :]
    R_eval = Y_eval - np.sum(Y_hat[:, t_settle:, band_sel, :], axis=0)

    e_front = float(np.sum(np.abs(Y_eval[:, :, :3]) ** 2)) + 1e-18
    e_rear = float(np.sum(np.abs(Y_eval[:, :, 4:6]) ** 2))
    e_tot = e_front + e_rear
    r_front = float(np.sum(np.abs(R_eval[:, :, :3]) ** 2))
    r_rear = float(np.sum(np.abs(R_eval[:, :, 4:6]) ** 2))
    sum_indiv = float(np.sum(np.abs(Y_hat[:, t_settle:, band_sel, :3]) ** 2) +
                      np.sum(np.abs(Y_hat[:, t_settle:, band_sel, 4:6]) ** 2))
    explained = float(np.sum(np.abs(np.sum(Y_hat[:, t_settle:, band_sel, :3], axis=0)) ** 2) +
                      np.sum(np.abs(np.sum(Y_hat[:, t_settle:, band_sel, 4:6], axis=0)) ** 2))

    diag = {
        "res_front_pct": 100.0 * r_front / e_front,
        "res_rear_pct": 100.0 * r_rear / (e_rear + 1e-18) if e_rear > 1e-12 else 0.0,
        "res_total_pct": 100.0 * (r_front + r_rear) / e_tot,
        "cross_pct": 100.0 * (explained - sum_indiv) / e_tot,
        "time_recon_err_db": 10.0 * math.log10(
            (float(np.sum((y_sum + residual - y6) ** 2)) + 1e-30) / (float(np.sum(y6 ** 2)) + 1e-30)
        ),
    }
    return y_hat, residual, diag


# ---------------------------------------------------------------------------
# Metrics per source & per scene
# ---------------------------------------------------------------------------

def _own_cell_rear_share(idx_k: int, S_pow: Sequence[np.ndarray], Y_pow: np.ndarray, band: np.ndarray) -> float:
    """Independent non-LS check: rear share in STFT cells owned >= +10 dB by stem idx_k."""
    lead = S_pow[idx_k][:, band]
    rest = sum(S_pow[j][:, band] for j in range(len(S_pow)) if j != idx_k)
    own = lead > 10.0 * (rest + 1e-15)
    if int(own.sum()) < 10:
        return float("nan")
    f_pow = float(np.sum(Y_pow[:, band, :3].sum(axis=2)[own]))
    r_pow = float(np.sum(Y_pow[:, band, 4:6].sum(axis=2)[own]))
    return r_pow / (f_pow + r_pow + 1e-18)


def evaluate_scene_output(
    scene: SceneSpec,
    y6_raw: np.ndarray,
    spk_model: atsp.SpeakerModel,
    include_floor_tap: bool = True,
) -> Dict[str, object]:
    n_avail = min(int(round(scene.duration_s * SR)), len(y6_raw) - LAT)
    assert n_avail > int(4.0 * SR), f"render too short: {len(y6_raw)}"
    y6 = y6_raw[LAT:LAT + n_avail]
    y_hat, residual, ls_diag = project_sources_ls(scene.stems, y6, include_floor_tap=include_floor_tap)

    i0 = int(round(SETTLE_S * SR))
    i_end = max(i0 + SR, n_avail - int(0.5 * SR))
    M_amp = spk_model.chain.M  # 8 x 6 bank-1 input matrix

    # Precompute per-frame (4 hops = 21.33 ms) speaker circuit frequency weights on N_FFT
    spk_bands = spk_model._bands_for(N_FFT)
    freqs_nfft = np.fft.rfftfreq(N_FFT, 1.0 / SR)
    band_surround = (freqs_nfft >= 160.0) & (freqs_nfft < 16000.0)
    band_atk = (freqs_nfft >= 200.0) & (freqs_nfft < 12000.0)
    band_own = (freqs_nfft >= 200.0) & (freqs_nfft < 16000.0)
    S_pow_own = [np.sum(np.abs(stft_multi(s.audio[i0:i_end])) ** 2, axis=2) for s in scene.stems]
    Y_pow_own = np.abs(stft_multi(y6[i0:i_end])) ** 2

    stem_metrics: Dict[str, Dict[str, float]] = {}
    for k, sp in enumerate(scene.stems):
        yk = y_hat[k, i0:i_end]  # (Ns, 6)
        sk = sp.audio[i0:i_end]  # (Ns, 2)

        # 1. PCM rear share in 160-16000 Hz
        Yk = stft_multi(yk)
        Sk = stft_multi(sk)
        Yk_p = np.abs(Yk[:, band_surround, :]) ** 2
        e_f = float(np.sum(Yk_p[:, :, :3]))
        e_r = float(np.sum(Yk_p[:, :, 4:6]))
        pcm_rear = e_r / (e_f + e_r + 1e-18)

        # 2. Independent owned-cell rear share (no LS)
        own_rear = _own_cell_rear_share(k, S_pow_own, Y_pow_own, band_own)

        # 3. Speaker-circuit rear share via amp_at_speakers.SpeakerModel (160-16000 Hz)
        gbp = spk_model.group_band_power(yk)
        spk_zone = sum(gbp[bn]["zone"] for bn in atsp.BAND_NAMES[2:])   # 160..16000 Hz
        spk_rear_p = sum(gbp[bn]["rear"] for bn in atsp.BAND_NAMES[2:])
        spk_rear = spk_rear_p / (spk_zone + spk_rear_p + 1e-18)

        # 4. Attack energy where rear >= front + 10 dB:
        #    (a) at J525 input buses (busLs^2 + busRs^2 vs busL^2 + busR^2 + busC^2) [old behind metric]
        #    (b) at J525 speaker circuits (rear circuits 6..9 vs zone circuits 0,1,10,11)
        step_h = 4  # 4 hops = 21.33 ms per onset frame
        n_f = (len(Yk) // step_h) * step_h
        Sk_atk = np.sum(np.abs(Sk[:n_f, band_atk, :]) ** 2, axis=(1, 2)).reshape(-1, step_h).sum(axis=1)
        # Positive onset rise above a 64 ms trailing EMA, gated above -42 dB of stem's p95 frame energy
        ema = np.zeros_like(Sk_atk)
        alpha_env = 1.0 - math.exp(-step_h * HOP / (0.064 * SR))
        cur = float(Sk_atk[0]) if len(Sk_atk) else 0.0
        for ti, val in enumerate(Sk_atk):
            ema[ti] = cur
            cur = cur + alpha_env * (float(val) - cur)
        e_floor = 1e-4 * float(np.percentile(Sk_atk, 95) + 1e-18)
        w_atk = np.where(Sk_atk > e_floor, np.maximum(0.0, Sk_atk - ema), 0.0)

        # Bus spectra in 200-12000 Hz
        U_bus = np.einsum("tfc,bc->tfb", Yk[:n_f, band_atk, :], M_amp)  # (T, Fb, 8)
        U2 = (U_bus.real ** 2 + U_bus.imag ** 2).reshape(-1, step_h, U_bus.shape[1], 8).sum(axis=1)
        p_bus_front = np.sum(U2[:, :, 0:3], axis=(1, 2))
        p_bus_rear = np.sum(U2[:, :, 4:6], axis=(1, 2))

        # Speaker circuit power per 21.33 ms frame in 160-16000 Hz
        U_full = np.einsum("tfc,bc->tfb", Yk[:n_f, :, :], M_amp)
        U_full2 = (U_full.real ** 2 + U_full.imag ** 2).reshape(-1, step_h, U_full.shape[1], 8).sum(axis=1)
        p_spk_zone = np.zeros(len(Sk_atk), dtype=np.float64)
        p_spk_rear = np.zeros(len(Sk_atk), dtype=np.float64)
        for bi in range(2, len(atsp.BANDS)):  # 160..16000 Hz
            fi0, fi1, mag2 = spk_bands[bi]
            ub = U_full2[:, fi0:fi1, :]  # (Nf, nb, 8)
            for o in spk_model._agg[bi]["front"] + spk_model._agg[bi]["centre"]:
                s_bus = spk_model.src[o]
                p_spk_zone += ub[:, :, s_bus] @ mag2[o]
            for o in spk_model._agg[bi]["rear"]:
                s_bus = spk_model.src[o]
                p_spk_rear += ub[:, :, s_bus] @ mag2[o]

        w_sum = float(np.sum(w_atk)) + 1e-18
        atk_bus10 = float(np.sum(w_atk[p_bus_rear >= 10.0 * (p_bus_front + 1e-18)])) / w_sum
        atk_spk10 = float(np.sum(w_atk[p_spk_rear >= 10.0 * (p_spk_zone + 1e-18)])) / w_sum

        # 5. Frame-to-frame stability (53.3 ms = 10 hops) of the source's rear share
        per = 10
        nf10 = (len(Yk) // per) * per
        s_in10 = np.sum(np.abs(Sk[:nf10, band_surround, :]) ** 2, axis=(1, 2)).reshape(-1, per).sum(axis=1)
        f10 = np.sum(Yk_p[:nf10, :, :3], axis=(1, 2)).reshape(-1, per).sum(axis=1)
        r10 = np.sum(Yk_p[:nf10, :, 4:6], axis=(1, 2)).reshape(-1, per).sum(axis=1)
        act10 = (s_in10 > 1e-3 * float(np.percentile(s_in10, 95) + 1e-18)) & ((f10 + r10) > 1e-14)
        sh10 = np.where(act10, r10 / np.maximum(f10 + r10, 1e-18), np.nan)
        valid_sh = sh10[~np.isnan(sh10)]
        diffs = np.abs(np.diff(sh10))
        valid_diffs = diffs[~np.isnan(diffs)]

        stem_metrics[sp.name] = {
            "role": sp.role,
            "pan": sp.pan,
            "pcm_rear": pcm_rear,
            "own_rear": own_rear,
            "spk_rear": spk_rear,
            "atk_bus10": atk_bus10,
            "atk_spk10": atk_spk10,
            "rear_std": float(np.std(valid_sh)) if len(valid_sh) >= 4 else 0.0,
            "rear_var": float(np.var(valid_sh)) if len(valid_sh) >= 4 else 0.0,
            "p95_step": float(np.percentile(valid_diffs, 95)) if len(valid_diffs) >= 4 else 0.0,
        }

    # Verse vs chorus section checks on full rendered 6ch output
    dur_eff = len(y6) / SR
    v_range = VERSE_RANGE_S if dur_eff >= 16.0 else (min(2.0, 0.2 * dur_eff), 0.55 * dur_eff)
    c_range = CHORUS_RANGE_S if dur_eff >= 16.0 else (0.55 * dur_eff, max(0.6 * dur_eff, dur_eff - 0.3))

    def _section_stats(t_lo: float, t_hi: float) -> Tuple[float, float, float]:
        a = max(0, int(round(t_lo * SR)))
        b = min(len(y6), int(round(t_hi * SR)))
        if b - a < 1024:
            return -120.0, 0.0, 0.0
        seg = y6[a:b]
        rf_f = float(np.mean(np.sum(seg[:, :3] ** 2, axis=1))) + 1e-18
        rf_r = float(np.mean(np.sum(seg[:, 4:6] ** 2, axis=1))) + 1e-18
        rear_dbfs = 10.0 * math.log10(rf_r)
        rf_db = 10.0 * math.log10(rf_r / rf_f)
        # 53 ms frame-to-frame dB step std of rear envelope (chatter check)
        blk = int(round(0.0533 * SR))
        nb = len(seg) // blk
        if nb <= 2:
            return rear_dbfs, rf_db, 0.0
        r_blk = np.mean(np.sum(seg[:nb * blk, 4:6] ** 2, axis=1).reshape(nb, blk), axis=1)
        r_db = 10.0 * np.log10(np.maximum(r_blk, 1e-12))
        step_std_db = float(np.std(np.diff(r_db)))
        return rear_dbfs, rf_db, step_std_db

    v_dbfs, v_rf, v_step = _section_stats(*v_range)
    c_dbfs, c_rf, c_step = _section_stats(*c_range)

    return {
        "scene": scene.name,
        "kind": scene.kind,
        "ls": ls_diag,
        "verse": {"rear_dbfs": v_dbfs, "rf_db": v_rf, "rear_step_std_db": v_step},
        "chorus": {"rear_dbfs": c_dbfs, "rf_db": c_rf, "rear_step_std_db": c_step},
        "stems": stem_metrics,
    }


# ---------------------------------------------------------------------------
# WAV I/O & Renderer execution
# ---------------------------------------------------------------------------

def write_wav2(path: str, x: np.ndarray) -> None:
    pcm = np.clip(np.round(x * 32767.0), -32768, 32767).astype("<i2")
    with wave.open(path, "wb") as w:
        w.setnchannels(2)
        w.setsampwidth(2)
        w.setframerate(SR)
        w.writeframes(pcm.tobytes())


def read_wav6(path: str) -> np.ndarray:
    with open(path, "rb") as f:
        buf = f.read()
    idx = buf.index(b"data")
    size = int.from_bytes(buf[idx + 4:idx + 8], "little")
    raw = buf[idx + 8:idx + 8 + size]
    return np.frombuffer(raw, "<i2").reshape(-1, 6).astype(np.float64) / 32768.0


def compile_default_renderer(out_bin: str) -> str:
    srcs = [
        os.path.join(HERE, "scene_render_hook.c"),
        os.path.join(REPO, "hook/audio/stereo_upmix.c"),
        os.path.join(REPO, "hook/audio/soundcheck.c"),
        os.path.join(REPO, "hook/audio/scene_engine_math.c"),
        os.path.join(REPO, "hook/audio/scene_clusters.c"),
        os.path.join(REPO, "hook/audio/scene_engine.c"),
        os.path.join(REPO, "hook/audio/scene_mask.c"),
        os.path.join(REPO, "hook/audio/scene_voc.c"),
        os.path.join(REPO, "hook/audio/scene_mask_worker.c"),
    ]
    cmd = [
        "cc", "-std=gnu99", "-O2", "-ffp-contract=off",
        "-I" + os.path.join(REPO, "hook"),
        "-I" + os.path.join(REPO, "hook/audio"),
        *srcs, "-lm", "-lpthread", "-o", out_bin,
    ]
    subprocess.run(cmd, check=True)
    return out_bin


def render_mix(render_bin: str, mask_blob: str, in_wav: str, out_wav: str, level: str,
               extra_args: Sequence[str] = ()) -> np.ndarray:
    cmd = [
        render_bin, in_wav, out_wav,
        "--vehicle", "on",
        "--level", level,
        "--mask-blob", mask_blob,
        *extra_args,
    ]
    subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    return read_wav6(out_wav)


def summarise_level(scene_results: Sequence[Dict[str, object]]) -> Dict[str, float]:
    panned = [m for sc in scene_results for m in sc["stems"].values() if m["role"] == "panned"]
    prot = [m for sc in scene_results for m in sc["stems"].values() if m["role"] == "protected"]

    def _agg(rows: Sequence[Dict[str, float]], key: str, fn=np.nanmean) -> float:
        vals = [r[key] for r in rows if not math.isnan(r[key])]
        return float(fn(vals)) if vals else float("nan")

    return {
        "panned_pcm_rear": _agg(panned, "pcm_rear"),
        "panned_own_rear": _agg(panned, "own_rear"),
        "panned_spk_rear": _agg(panned, "spk_rear"),
        "panned_atk_bus10": _agg(panned, "atk_bus10"),
        "panned_atk_spk10": _agg(panned, "atk_spk10"),
        "panned_rear_std": _agg(panned, "rear_std"),
        "panned_rear_var": _agg(panned, "rear_var"),
        "panned_p95_step": _agg(panned, "p95_step"),
        "prot_pcm_rear_mean": _agg(prot, "pcm_rear"),
        "prot_pcm_rear_max": _agg(prot, "pcm_rear", np.nanmax),
        "prot_spk_rear_mean": _agg(prot, "spk_rear"),
        "prot_atk_bus10_mean": _agg(prot, "atk_bus10"),
        "prot_atk_spk10_mean": _agg(prot, "atk_spk10"),
        "verse_rear_dbfs_mean": float(np.mean([sc["verse"]["rear_dbfs"] for sc in scene_results])),
        "verse_rf_db_mean": float(np.mean([sc["verse"]["rf_db"] for sc in scene_results])),
        "verse_step_std_db_max": float(np.max([sc["verse"]["rear_step_std_db"] for sc in scene_results])),
        "res_total_pct_mean": float(np.mean([sc["ls"]["res_total_pct"] for sc in scene_results])),
        "res_rear_pct_mean": float(np.mean([sc["ls"]["res_rear_pct"] for sc in scene_results])),
    }


def format_report(results_by_level: Dict[str, List[Dict[str, object]]]) -> str:
    lines: List[str] = []
    lines.append("Known-source placement test bed (LS projection + SpeakerModel [model-only for J525 buses/speakers])")
    lines.append("=" * 108)
    for lvl, sc_list in results_by_level.items():
        lines.append(f"\nLEVEL: {lvl.upper()}")
        lines.append("-" * 108)
        for sc in sc_list:
            ls = sc["ls"]
            v = sc["verse"]
            c = sc["chorus"]
            lines.append(
                f"Scene {sc['scene']} ({sc['kind']}): "
                f"LS residual total={ls['res_total_pct']:.2f}% (front={ls['res_front_pct']:.2f}%, rear={ls['res_rear_pct']:.2f}%), "
                f"cross={ls['cross_pct']:+.2f}% | "
                f"verse rear={v['rear_dbfs']:.1f} dBFS (r-f {v['rf_db']:+.1f} dB, step_std {v['rear_step_std_db']:.2f} dB) | "
                f"chorus rear={c['rear_dbfs']:.1f} dBFS (r-f {c['rf_db']:+.1f} dB)"
            )
            lines.append(
                f"  {'stem':<16s} {'role':<9s} {'pan':>5s} | {'pcm_rear':>8s} {'own_rear':>8s} {'spk_rear':>8s} | "
                f"{'atk_bus10':>9s} {'atk_spk10':>9s} | {'rear_std':>8s} {'rear_var':>8s} {'p95_step':>8s}"
            )
            for sname, m in sc["stems"].items():
                own_s = f"{m['own_rear']:8.3f}" if not math.isnan(m["own_rear"]) else "     n/a"
                lines.append(
                    f"  {sname:<16s} {m['role']:<9s} {m['pan']:+5.2f} | "
                    f"{m['pcm_rear']:8.3f} {own_s} {m['spk_rear']:8.3f} | "
                    f"{100*m['atk_bus10']:8.1f}% {100*m['atk_spk10']:8.1f}% | "
                    f"{m['rear_std']:8.3f} {m['rear_var']:8.4f} {m['p95_step']:8.3f}"
                )
        s = summarise_level(sc_list)
        lines.append(
            f"SUMMARY {lvl.upper():<7s} | "
            f"panned: pcm_rear={s['panned_pcm_rear']:.3f} own={s['panned_own_rear']:.3f} spk_rear={s['panned_spk_rear']:.3f} "
            f"atk_bus10={100*s['panned_atk_bus10']:.1f}% atk_spk10={100*s['panned_atk_spk10']:.1f}% "
            f"std={s['panned_rear_std']:.3f} (var={s['panned_rear_var']:.4f}) | "
            f"protected: pcm_rear={s['prot_pcm_rear_mean']:.3f} (max {s['prot_pcm_rear_max']:.3f}) "
            f"spk_rear={s['prot_spk_rear_mean']:.3f} atk_bus10={100*s['prot_atk_bus10_mean']:.1f}% | "
            f"verse r-f={s['verse_rf_db_mean']:+.1f} dB (step_std_max={s['verse_step_std_db_max']:.2f} dB) | "
            f"LS res={s['res_total_pct_mean']:.2f}% (rear {s['res_rear_pct_mean']:.2f}%)"
        )
    return "\n".join(lines)


def run_suite(
    render_bin: Optional[str] = None,
    mask_blob: str = DEFAULT_BLOB,
    corpus_dir: Optional[str] = DEFAULT_CORPUS,
    levels: Sequence[str] = ("normal", "intense"),
    duration_s: float = 24.0,
    extra_args: Sequence[str] = (),
) -> Dict[str, List[Dict[str, object]]]:
    scenes = build_synthetic_scenes(duration_s=duration_s)
    if corpus_dir:
        scenes.extend(build_corpus_scenes(corpus_dir, duration_s=duration_s))

    spk_model = atsp.SpeakerModel()
    results_by_level: Dict[str, List[Dict[str, object]]] = {lvl: [] for lvl in levels}

    with tempfile.TemporaryDirectory(prefix="upmix_testbed_") as tmp:
        rbin = render_bin or compile_default_renderer(os.path.join(tmp, "scene_render_hook"))
        for sc in scenes:
            in_wav = os.path.join(tmp, f"{sc.name}.wav")
            mix = sum(s.audio for s in sc.stems)
            write_wav2(in_wav, mix)
            for lvl in levels:
                out_wav = os.path.join(tmp, f"{sc.name}_{lvl}.wav")
                y6 = render_mix(rbin, mask_blob, in_wav, out_wav, lvl, extra_args=extra_args)
                results_by_level[lvl].append(
                    evaluate_scene_output(sc, y6, spk_model, include_floor_tap=(lvl == "intense"))
                )
    return results_by_level


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--render", default="", help="Path to compiled scene_render_hook (compiled to temp if omitted)")
    ap.add_argument("--mask-blob", default=DEFAULT_BLOB, help="Path to SMSKNET1 weights blob")
    ap.add_argument("--corpus", default=DEFAULT_CORPUS, help="Corpus dir for recombined scenes ('' or 'none' disables)")
    ap.add_argument("--levels", default="normal,intense", help="Comma-separated levels (off,normal,intense)")
    ap.add_argument("--duration", type=float, default=24.0, help="Per-scene duration in seconds")
    ap.add_argument("--json", default="", help="Optional path to write JSON results")
    ap.add_argument("extra", nargs=argparse.REMAINDER, help="Extra args after '--' forwarded to scene_render_hook")
    args = ap.parse_args()

    extra = list(args.extra)
    if extra and extra[0] == "--":
        extra = extra[1:]
    corpus = None if args.corpus in ("", "none", "off") else args.corpus
    levels = [s.strip() for s in args.levels.split(",") if s.strip()]

    res = run_suite(
        render_bin=args.render or None,
        mask_blob=args.mask_blob,
        corpus_dir=corpus,
        levels=levels,
        duration_s=args.duration,
        extra_args=extra,
    )
    print(format_report(res))
    if args.json:
        with open(args.json, "w") as f:
            json.dump(res, f, indent=2)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
