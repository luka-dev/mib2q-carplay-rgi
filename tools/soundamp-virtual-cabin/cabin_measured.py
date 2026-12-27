#!/usr/bin/env python3
"""Measured 5.1.2 cabin IR extraction, MusicP validation, electrical/acoustic
decomposition, rendering, and seat-level audit for SoundAmp Virtual Cabin.

Pure NumPy + Python stdlib (no SciPy/soundfile dependency required).

Key integrity guarantees:
  - Every extracted IR manifest carries SHA-256 hashes of all 8 WAVs, explicit
    calibration file, clock ppm, marker scores, and same-take voice superposition
    verification (detecting mid-recording USB/QSA clock slips automatically!).
  - Outside each channel's swept frequency band, H(f) is explicitly zeroed with
    a smooth cosine edge taper (no invented extrapolation).
  - Never silently normalizes or clips; all relative gains, delays, and polarities
    across L, R, C, LFE, Ls, Rs, TFL, TFR are preserved.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import math
import struct
from pathlib import Path
import numpy as np

from amp_512_model import CH_512, J525ElectronicModel, SR

AUDIT_BANDS = (
    (40, 80),
    (80, 160),
    (160, 400),
    (400, 1000),
    (1000, 2500),
    (2500, 5000),
    (5000, 10000),
    (10000, 16000),
)
OCTAVE_BANDS = (
    (56, 120),
    (120, 250),
    (250, 500),
    (500, 1000),
    (1000, 2000),
    (2000, 4000),
    (4000, 8000),
    (8000, 16000),
)


# ---------------------------------------------------------------------------
# Pure-NumPy WAV & CPAB I/O
# ---------------------------------------------------------------------------

def sha256_file(path: Path) -> str:
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def read_wav(path: Path) -> tuple[np.ndarray, int]:
    """Read PCM16/24/32 or float32/64 WAV -> (float64 [frames, channels], sr)."""
    buf = Path(path).read_bytes()
    if len(buf) < 44 or buf[:4] != b'RIFF' or buf[8:12] != b'WAVE':
        raise ValueError(f'Not a RIFF WAVE file: {path}')
    i = 12
    fmt = nch = sr = bits = None
    while i + 8 <= len(buf):
        cid = buf[i:i + 4]
        clen = struct.unpack_from('<I', buf, i + 4)[0]
        i += 8
        if i + clen > len(buf):
            raise ValueError(f'Truncated chunk {cid!r} in {path}')
        if cid == b'fmt ':
            fmt, nch, sr, _, _, bits = struct.unpack_from('<HHIIHH', buf, i)
            if fmt == 65534 and clen >= 40:
                fmt = struct.unpack_from('<H', buf, i + 24)[0]
        elif cid == b'data':
            if fmt is None:
                raise ValueError(f'WAV data before fmt in {path}')
            raw = buf[i:i + clen]
            if fmt == 3 and bits == 32:
                arr = np.frombuffer(raw, dtype='<f4').astype(np.float64)
            elif fmt == 3 and bits == 64:
                arr = np.frombuffer(raw, dtype='<f8').astype(np.float64)
            elif fmt == 1 and bits == 16:
                arr = np.frombuffer(raw, dtype='<i2').astype(np.float64) / 32768.0
            elif fmt == 1 and bits == 32:
                arr = np.frombuffer(raw, dtype='<i4').astype(np.float64) / 2147483648.0
            elif fmt == 1 and bits == 24:
                b = np.frombuffer(raw, dtype=np.uint8).reshape(-1, 3)
                v = (
                    b[:, 0].astype(np.int32)
                    | (b[:, 1].astype(np.int32) << 8)
                    | (b[:, 2].astype(np.int8).astype(np.int32) << 16)
                )
                arr = v.astype(np.float64) / 8388608.0
            else:
                raise ValueError(f'Unsupported WAV format={fmt} bits={bits} in {path}')
            if len(arr) % nch != 0:
                raise ValueError(f'Data length not divisible by {nch} channels in {path}')
            data = arr.reshape(-1, nch)
            if not np.isfinite(data).all():
                raise ValueError(f'Non-finite samples in {path}')
            return data, int(sr)
        i += clen + (clen & 1)
    raise ValueError(f'No data chunk in {path}')


def write_wav_f64(path: Path, data: np.ndarray, sr: int = SR) -> None:
    """Write IEEE float64 WAV (lossless scientific storage for IRs)."""
    arr = np.asarray(data, dtype='<f8')
    if arr.ndim == 1:
        arr = arr[:, None]
    if arr.ndim != 2 or not np.isfinite(arr).all():
        raise ValueError('Expected finite 2D audio array')
    frames, nch = arr.shape
    raw = arr.tobytes(order='C')
    byte_rate = sr * nch * 8
    block_align = nch * 8
    header = struct.pack(
        '<4sI4s4sIHHIIHH4sI',
        b'RIFF', 36 + len(raw), b'WAVE',
        b'fmt ', 16, 3, nch, sr, byte_rate, block_align, 64,
        b'data', len(raw),
    )
    Path(path).parent.mkdir(parents=True, exist_ok=True)
    Path(path).write_bytes(header + raw)


def write_wav_f32(path: Path, data: np.ndarray, sr: int = SR) -> None:
    """Write IEEE float32 WAV (preserves over-range samples without clipping)."""
    arr = np.asarray(data, dtype='<f4')
    if arr.ndim == 1:
        arr = arr[:, None]
    if arr.ndim != 2 or not np.isfinite(arr).all():
        raise ValueError('Expected finite 2D audio array')
    frames, nch = arr.shape
    raw = arr.tobytes(order='C')
    byte_rate = sr * nch * 4
    block_align = nch * 4
    header = struct.pack(
        '<4sI4s4sIHHIIHH4sI',
        b'RIFF', 36 + len(raw), b'WAVE',
        b'fmt ', 16, 3, nch, sr, byte_rate, block_align, 32,
        b'data', len(raw),
    )
    Path(path).parent.mkdir(parents=True, exist_ok=True)
    Path(path).write_bytes(header + raw)


def parse_cpab(path: Path) -> dict:
    """Parse CPAB0001..CPABDONE digital A/B capture file (matching cabin-lab/dsp.js)."""
    buf = Path(path).read_bytes()
    if len(buf) < 16 or buf[:8] != b'CPAB0001' or buf[-8:] != b'CPABDONE':
        raise ValueError(f'Invalid or incomplete CPAB file: {path}')
    end = len(buf) - 8
    p = 8
    packets = {1: [], 2: [], 3: []}
    while p < end:
        if p + 32 > end:
            raise ValueError('Truncated CPAB packet header')
        pid, nch, sr, frames, ms, seq, flags, kind = struct.unpack_from('<8I', buf, p)
        p += 32
        if pid not in packets or nch not in (2, 6, 8) or sr != SR:
            raise ValueError(f'Unsupported CPAB packet header pid={pid} nch={nch} sr={sr}')
        bps = 2 if pid == 2 else 4
        nbytes = frames * nch * bps
        if p + nbytes > end:
            raise ValueError('Truncated CPAB payload')
        packets[pid].append((nch, frames, ms, flags, kind, p, nbytes))
        p += nbytes

    a_id = 1 if packets[1] else 2
    out = {}
    for label, pid in (('a', a_id), ('b', 3)):
        q = packets[pid]
        good = [idx for idx, x in enumerate(q) if x[3] == 0 and x[1] > 0]
        if not good:
            raise ValueError(f'No clean packets for track {label} in {path}')
        first, last = good[0], good[-1]
        nch = q[first][0]
        chunks = []
        for x in q[first:last + 1]:
            if x[3] != 0 or x[1] <= 0 or x[0] != nch:
                raise ValueError(f'Internal gap or format change in CPAB track {label}')
            off, nb = x[5], x[6]
            if pid == 1:
                arr = np.frombuffer(buf, dtype='<f4', offset=off, count=x[1] * nch).astype(np.float64)
            elif pid == 2:
                arr = np.frombuffer(buf, dtype='<i2', offset=off, count=x[1] * nch).astype(np.float64) / 32768.0
            else:
                arr = np.frombuffer(buf, dtype='<i4', offset=off, count=x[1] * nch).astype(np.float64) / 2147483648.0
            chunks.append(arr.reshape(-1, nch))
        arr_full = np.concatenate(chunks, axis=0)
        if label == 'a' and nch == 6:
            arr_full = arr_full[:, [1, 2, 0, 5, 3, 4]]
        out[label] = arr_full
    out['mode'] = 'buffered' if a_id == 1 else 'realtime'
    out['source_channels'] = out['a'].shape[1]
    out['output_channels'] = out['b'].shape[1]
    return out


# ---------------------------------------------------------------------------
# Signal processing primitives (pure NumPy)
# ---------------------------------------------------------------------------

def fft_convolve(x: np.ndarray, h: np.ndarray) -> np.ndarray:
    x = np.asarray(x, dtype=np.float64)
    h = np.asarray(h, dtype=np.float64)
    n = len(x) + len(h) - 1
    nfft = 1 << (n - 1).bit_length()
    return np.fft.irfft(np.fft.rfft(x, nfft) * np.fft.rfft(h, nfft), nfft)[:n]


def bandpass_fft(x: np.ndarray, lo: float, hi: float, sr: int = SR) -> np.ndarray:
    f = np.fft.rfftfreq(len(x), 1.0 / sr)
    return np.fft.irfft(np.fft.rfft(x) * ((f >= lo) & (f <= hi)), len(x))


def cabin_chirp(lo: float, hi: float, length: int, sr: int = SR) -> np.ndarray:
    """Exact log-sweep matching tools/cabin-lab/dsp.js."""
    T = length / float(sr)
    k = math.log(hi / lo) / T
    t = np.arange(length, dtype=np.float64) / float(sr)
    fade = np.sin(np.minimum(1.0, np.minimum(t / 0.012, (T - t) / 0.012)) * (math.pi / 2.0))
    return (10.0 ** (-24.0 / 20.0)) * np.sin(2.0 * math.pi * lo / k * np.expm1(t * k)) * fade * fade


def find_marker(x: np.ndarray, which: str, length: int) -> tuple[int, float]:
    s = cabin_chirp(1800.0, 8400.0, length) if which == 'start' else cabin_chirp(8400.0, 1800.0, length)
    s2 = s[::2]
    x2 = x[::2]
    n = 1 << (len(s2) + len(x2) - 1).bit_length()
    cc = np.fft.irfft(np.fft.rfft(x2, n) * np.fft.rfft(s2, n).conj(), n)
    limit = (len(x) - length) // 2 + 1
    best = int(np.argmax(np.abs(cc[:limit])))
    s_en = float(np.dot(s, s))
    at, score = 0, 0.0
    for j in range(max(0, 2 * best - 8), min(len(x) - length, 2 * best + 8) + 1):
        seg = x[j:j + length]
        v = abs(float(np.dot(s, seg))) / math.sqrt(s_en * float(np.dot(seg, seg)) + 1e-30)
        if v > score:
            at, score = j, v
    if score <= 0.09:
        raise ValueError(f'Weak or missing {which} marker (score={score:.3f})')
    return at, score


def slice_lagrange(x: np.ndarray, offset: float, ratio: float, pos: float, n: int) -> np.ndarray:
    """4-point cubic Lagrange resampling on timeline (matches cabin-lab/dsp.js)."""
    u = offset + ratio * (pos + np.arange(n, dtype=np.float64))
    if u[0] < 0 or u[-1] + 1 >= len(x):
        raise ValueError(f'Slice out of bounds: u=[{u[0]:.1f}, {u[-1]:.1f}], len={len(x)}')
    j = np.floor(u).astype(np.int64)
    f = u - j
    xm1 = np.where(j - 1 >= 0, x[np.clip(j - 1, 0, len(x) - 1)], 0.0)
    x0 = x[j]
    x1 = x[j + 1]
    x2 = np.where(j + 2 < len(x), x[np.clip(j + 2, 0, len(x) - 1)], 0.0)
    return (
        x0 * (1.0 - f) * (1.0 + f) * (2.0 - f) / 2.0
        + x1 * f * (1.0 + f) * (2.0 - f) / 2.0
        - xm1 * f * (1.0 - f) * (2.0 - f) / 6.0
        - x2 * f * (1.0 - f) * (1.0 + f) / 6.0
    )


def load_dayton_calibration(path: Path) -> tuple[np.ndarray, np.ndarray]:
    pts = []
    for line in Path(path).read_text().splitlines()[1:]:
        parts = line.strip().split()
        if len(parts) >= 2:
            pts.append((float(parts[0]), float(parts[1])))
    if len(pts) < 2:
        raise ValueError(f'Invalid Dayton calibration file: {path}')
    arr = np.asarray(pts, dtype=np.float64)
    return arr[:, 0], arr[:, 1]


def cal_db_at(cal_f: np.ndarray, cal_db: np.ndarray, freqs_hz: np.ndarray) -> np.ndarray:
    fc = np.clip(np.maximum(freqs_hz, 1e-3), cal_f[0], cal_f[-1])
    return np.interp(np.log(fc), np.log(cal_f), cal_db)


def cosine_band_taper(freqs: np.ndarray, lo: float, hi: float) -> np.ndarray:
    taper = np.zeros_like(freqs, dtype=np.float64)
    lo_in = lo * 1.08
    hi_in = hi / 1.05
    taper[(freqs >= lo_in) & (freqs <= hi_in)] = 1.0
    m1 = (freqs >= lo) & (freqs < lo_in)
    taper[m1] = 0.5 * (1.0 - np.cos(math.pi * (freqs[m1] - lo) / (lo_in - lo)))
    m2 = (freqs > hi_in) & (freqs <= hi)
    taper[m2] = 0.5 * (1.0 + np.cos(math.pi * (freqs[m2] - hi_in) / (hi - hi_in)))
    return taper


def _db10(power: float) -> float:
    return float(10.0 * math.log10(max(float(power), 1e-30)))


def _db20(amp: float) -> float:
    return float(20.0 * math.log10(max(float(amp), 1e-15)))


# ---------------------------------------------------------------------------
# 1. Extract verified 48 kHz 8ch IR manifest from raw cabin-lab recording
# ---------------------------------------------------------------------------

def extract_ir_set(
    mic_wav_path: Path,
    signals_json_path: Path,
    out_dir: Path,
    *,
    seat: str,
    state: str,
    cal_path: Path | None = None,
    apply_cal: bool = True,
    stimulus_wav_path: Path | None = None,
    clock_ppm_override: float | None = None,
    channel_gain_adjust_db: dict[str, float] | None = None,
    pre_ms: float = 20.0,
    post_ms: float = 140.0,
    reg_lambda: float = 1e-5,
) -> dict:
    """Deconvolve full 48 kHz impulse responses for all 8 channels of a 5.1.2 take.

    Runs same-take voice superposition verification when stimulus_wav_path is supplied,
    flagging any mid-recording USB/QSA clock slip explicitly in the manifest.
    """
    mic_wav_path = Path(mic_wav_path).resolve()
    out_dir = Path(out_dir).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)

    meta = json.loads(Path(signals_json_path).read_text())['8']
    x_raw, sr = read_wav(mic_wav_path)
    if sr != SR:
        raise ValueError(f'Expected {SR} Hz mic WAV, got {sr}')
    x = x_raw[:, 0]
    if float(np.max(np.abs(x))) >= 0.999:
        raise ValueError(f'Clipped microphone recording: {mic_wav_path}')

    p0, p1 = meta['parts'][0], meta['parts'][-1]
    s_at, s_sc = find_marker(x, 'start', p0['length'])
    e_at, e_sc = find_marker(x, 'end', p1['length'])
    marker_ratio = (e_at - s_at) / float(p1['start'] - p0['start'])
    marker_ppm = (marker_ratio - 1.0) * 1e6

    if clock_ppm_override is not None:
        ratio = 1.0 + float(clock_ppm_override) * 1e-6
        clock_source = 'explicit_override'
    else:
        ratio = marker_ratio
        clock_source = 'start_end_markers'
    offset = s_at - ratio * p0['start']
    used_ppm = (ratio - 1.0) * 1e6

    cal_f = cal_db = None
    if cal_path is not None:
        cal_f, cal_db = load_dayton_calibration(Path(cal_path))

    nfft = 131072
    lead = round(0.04 * SR)
    freqs = np.fft.rfftfreq(nfft, 1.0 / SR)
    pre_n = round(pre_ms * SR / 1000.0)
    post_n = round(post_ms * SR / 1000.0)
    ir_len = pre_n + post_n

    if apply_cal and cal_f is not None:
        cal_corr = 10.0 ** (-cal_db_at(cal_f, cal_db, freqs) / 20.0)
    else:
        cal_corr = np.ones_like(freqs)

    # Gentle edge window so truncated tails never click
    edge_win = np.ones(ir_len, dtype=np.float64)
    e_in = round(0.002 * SR)
    e_out = round(0.010 * SR)
    edge_win[:e_in] = 0.5 * (1.0 - np.cos(math.pi * np.arange(e_in) / e_in))
    edge_win[-e_out:] = 0.5 * (1.0 + np.cos(math.pi * np.arange(e_out) / e_out))

    gain_adj = dict(channel_gain_adjust_db or {})
    irs_uncal: dict[str, np.ndarray] = {}
    responses_manifest = {}
    warnings = []
    if abs(marker_ppm) > 40.0 and clock_ppm_override is None:
        warnings.append(
            f'marker clock drift {marker_ppm:+.2f} ppm exceeds 40 ppm; suspect mid-take buffer slip or reflection lock'
        )

    for p in meta['parts']:
        if p['tag'] != 'sweep':
            continue
        name = meta['channels'][p['channels'][0]]
        lo, hi = float(p['lo']), float(p['hi'])
        src = cabin_chirp(lo, hi, p['length'])
        bx = np.zeros(nfft, dtype=np.float64)
        bx[lead:lead + len(src)] = src
        X = np.fft.rfft(bx)
        y = slice_lagrange(x, offset, ratio, p['start'] - lead, p['length'] + lead + round(0.28 * SR))
        Y = np.fft.rfft(y, nfft)
        noise = slice_lagrange(x, offset, ratio, p['start'] - lead, lead)
        snr_db = _db10(float(np.mean(y[lead:lead + p['length']] ** 2)) / (float(np.mean(noise ** 2)) + 1e-30))

        max_pow = float(np.max(np.abs(X) ** 2))
        taper = cosine_band_taper(freqs, lo, hi)
        H_raw = (Y * np.conj(X)) / (np.abs(X) ** 2 + max_pow * reg_lambda) * taper
        H_out = H_raw * cal_corr

        adj_db = float(gain_adj.get(name, 0.0))
        adj_lin = 10.0 ** (adj_db / 20.0)

        h_raw_full = np.fft.irfft(H_raw, nfft)
        h_raw = np.concatenate([h_raw_full[nfft - pre_n:], h_raw_full[:post_n]]) * edge_win * adj_lin
        irs_uncal[name] = h_raw

        h_full = np.fft.irfft(H_out, nfft)
        h = np.concatenate([h_full[nfft - pre_n:], h_full[:post_n]]) * edge_win * adj_lin

        search_end = pre_n + round(0.06 * SR)
        pk_idx = int(np.argmax(np.abs(h[:search_end])))
        pk_ms = (pk_idx - pre_n) * 1000.0 / SR
        pk_val = float(h[pk_idx])

        wav_name = f'{name}.wav'
        wav_out = out_dir / wav_name
        write_wav_f64(wav_out, h[:, None], SR)

        responses_manifest[name] = {
            'file': wav_name,
            'sha256': sha256_file(wav_out),
            'gain_db': 0.0,
            'applied_adjust_db': adj_db,
            'sweep_band_hz': [lo, hi],
            'peak_ms': round(pk_ms, 4),
            'peak_sample_from_zero': int(pk_idx - pre_n),
            'peak_polarity': '+' if pk_val >= 0.0 else '-',
            'snr_db': round(snr_db, 2),
            'ir_energy_db': round(_db10(float(np.sum(h * h))), 2),
        }

    # Same-take linear superposition check (in raw mic domain to avoid mic phase bias)
    superposition = {}
    if stimulus_wav_path is not None:
        stim, s_sr = read_wav(Path(stimulus_wav_path))
        if s_sr != SR or stim.shape[1] != 8:
            raise ValueError('stimulus WAV must be 48 kHz 8ch')
        for p in meta['parts']:
            if p['tag'] != 'voice':
                continue
            tag = '+'.join(meta['channels'][c] for c in p['channels'])
            v_real = slice_lagrange(x, offset, ratio, p['start'], p['length'])
            v_pred = np.zeros(p['length'] + ir_len - 1, dtype=np.float64)
            for ci in p['channels']:
                cname = meta['channels'][ci]
                # Undo any post-hoc gain adjustment when checking against this take's own mic audio
                inv_adj = 10.0 ** (-float(gain_adj.get(cname, 0.0)) / 20.0)
                v_pred += fft_convolve(stim[p['start']:p['start'] + p['length'], ci], irs_uncal[cname] * inv_adj)
            v_pred = v_pred[pre_n:pre_n + p['length']]
            a = bandpass_fft(v_pred, 300.0, 3500.0)
            b = bandpass_fft(v_real, 300.0, 3500.0)
            r = float(np.dot(a, b) / math.sqrt(float(np.dot(a, a)) * float(np.dot(b, b)) + 1e-30))
            err_db = _db10((float(np.dot(a, a)) + 1e-30) / (float(np.dot(b, b)) + 1e-30))
            superposition[tag] = {'waveform_r_300_3500': round(r, 4), 'pred_minus_real_db': round(err_db, 2)}
            if r < 0.85:
                warnings.append(f'same-take superposition voice {tag} degraded (r={r:+.3f}); possible mid-take slip')

    cal_desc = (
        f'{Path(cal_path).name} (applied={apply_cal}, zero-phase magnitude)'
        if cal_path is not None else 'none'
    )
    manifest = {
        'schema_version': 1,
        'sample_rate': SR,
        'domain': 'most_inputs_512',
        'channels': list(CH_512),
        'ir_channels': 1,
        'pre_delay_samples': int(pre_n),
        'ir_length_samples': int(ir_len),
        'provenance': {
            'kind': 'measured',
            'description': (
                f'Measured 8ch 5.1.2 cabin impulse responses extracted from {mic_wav_path.name} '
                f'(seat {seat}, {state}); end-to-end MOST/CarPlay -> J525 5.1.2 -> cabin -> iMM-6C.'
            ),
            'source_mic_wav': str(mic_wav_path),
            'source_mic_sha256': sha256_file(mic_wav_path),
            'calibration_applied': bool(apply_cal and cal_f is not None),
        },
        'capture': {
            'seat': seat,
            'state': state,
            'microphone_calibration': cal_desc,
            'level_reference': 'relative_to_digital_full_scale_at_fixed_mmi_volume',
            'clock_source': clock_source,
            'clock_ppm_used': round(used_ppm, 3),
            'marker_clock_ppm': round(marker_ppm, 3),
            'marker_scores': {'start': round(s_sc, 4), 'end': round(e_sc, 4)},
        },
        'superposition_check': superposition,
        'warnings': warnings,
        'responses': responses_manifest,
    }
    manifest_path = out_dir / 'manifest.json'
    manifest_path.write_text(json.dumps(manifest, indent=2, allow_nan=False) + '\n')
    return manifest


# ---------------------------------------------------------------------------
# 2. Load & render through measured 8ch manifest
# ---------------------------------------------------------------------------

def load_measured_manifest(manifest_path: Path) -> tuple[dict[str, np.ndarray], dict]:
    path = Path(manifest_path).resolve()
    m = json.loads(path.read_text())
    if m.get('schema_version') != 1 or m.get('sample_rate') != SR or m.get('domain') != 'most_inputs_512':
        raise ValueError(f'Expected schema_version=1, 48kHz, domain=most_inputs_512 in {path}')
    if m.get('channels') != list(CH_512):
        raise ValueError('Manifest channels must match exact L..TFR order')
    irs = {}
    ir_ch = None
    for ch in CH_512:
        rec = m['responses'][ch]
        f = (path.parent / rec['file']).resolve()
        if sha256_file(f) != rec['sha256']:
            raise ValueError(f'{ch}: response SHA-256 mismatch')
        arr, sr = read_wav(f)
        if sr != SR or arr.shape[1] not in (1, 2):
            raise ValueError(f'{ch}: expected 48kHz mono or stereo IR')
        if ir_ch is None:
            ir_ch = arr.shape[1]
        elif arr.shape[1] != ir_ch:
            raise ValueError('Mixed mono/stereo IRs in manifest')
        gain = float(rec.get('gain_db', 0.0))
        irs[ch] = arr * (10.0 ** (gain / 20.0))
    return irs, m


def render_measured_512(pcm8: np.ndarray, manifest_path: Path, *, trim_pre_delay: bool = True) -> tuple[np.ndarray, dict]:
    """Convolve 8-channel L..TFR audio with hash-verified measured cabin IRs."""
    x = np.asarray(pcm8, dtype=np.float64)
    if x.ndim != 2 or x.shape[1] != 8 or len(x) == 0 or not np.isfinite(x).all():
        raise ValueError('Expected finite nonempty [frames, 8] audio')
    irs, meta = load_measured_manifest(manifest_path)
    out_ch = irs['L'].shape[1]
    ir_len = max(len(h) for h in irs.values())
    out = np.zeros((len(x) + ir_len - 1, out_ch), dtype=np.float64)
    for ci, ch in enumerate(CH_512):
        h = irs[ch]
        for ear in range(out_ch):
            y = fft_convolve(x[:, ci], h[:, ear])
            out[:len(y), ear] += y
    pre_n = int(meta.get('pre_delay_samples', 0))
    if trim_pre_delay and pre_n > 0:
        out = out[pre_n:]
    return out, meta


# ---------------------------------------------------------------------------
# 3. End-to-end hardware validation on paired CPAB + real mic music take
# ---------------------------------------------------------------------------

def _rms_envelope(sig: np.ndarray, win_samples: int = 960, hop: int = 480) -> np.ndarray:
    n = (len(sig) - win_samples) // hop + 1
    if n <= 1:
        return np.array([math.sqrt(float(np.mean(sig * sig)))])
    # Fast cumulative sum of squares
    cs = np.concatenate([[0.0], np.cumsum(sig * sig)])
    starts = np.arange(n) * hop
    return np.sqrt(np.maximum(0.0, (cs[starts + win_samples] - cs[starts]) / float(win_samples)))


def validate_music_prediction(
    cpab_path: Path,
    mic_wav_path: Path,
    manifest_path: Path,
) -> dict:
    """Validate linear cabin IR manifest against paired MMI output (B) + real mic recording."""
    cpab = parse_cpab(cpab_path)
    b8 = cpab['b']
    if b8.shape[1] != 8:
        raise ValueError(f'Expected 8-channel B output in {cpab_path}, got {b8.shape[1]}')
    mic_arr, sr = read_wav(mic_wav_path)
    if sr != SR:
        raise ValueError(f'Expected 48 kHz mic WAV, got {sr}')
    mic = mic_arr[:, 0]

    irs, meta = load_measured_manifest(manifest_path)
    if meta.get('provenance', {}).get('calibration_applied'):
        raise ValueError(
            'Use an uncalibrated (raw mic domain, --no-cal) manifest to compare directly against raw mic WAV'
        )
    if irs['L'].shape[1] != 1:
        raise ValueError('MusicP mic validation requires a mono measured manifest')

    # Render full 8ch prediction + channel-ablation subsets
    def synth(active_indices):
        y = np.zeros(len(b8) + len(irs['L']) - 1, dtype=np.float64)
        for ci in active_indices:
            y += fft_convolve(b8[:, ci], irs[CH_512[ci]][:, 0])
        return y

    y_full = synth(range(8))
    y_lr = synth((0, 1))
    y_lrc = synth((0, 1, 2))

    # Coarse alignment in 300-3500 Hz
    u0 = bandpass_fft(y_full, 300.0, 3500.0)
    v0 = bandpass_fft(mic, 300.0, 3500.0)
    nfft_c = 1 << (len(u0) + len(v0) - 1).bit_length()
    cc = np.fft.irfft(np.fft.rfft(v0, nfft_c) * np.fft.rfft(u0, nfft_c).conj(), nfft_c)
    lag = int(np.argmax(np.abs(cc)))
    if lag >= nfft_c // 2:
        lag -= nfft_c

    start_p = max(0, -lag) + 2 * SR
    end_p = min(len(y_full), len(mic) - lag) - 2 * SR
    if end_p - start_p < 6 * SR:
        raise ValueError('Insufficient overlap between CPAB and mic recording')

    # Fit linear clock drift across 4s blocks
    xs, ys = [], []
    pad = 2400
    for s0 in range(start_p, end_p - 4 * SR, 2 * SR):
        u = bandpass_fft(y_full[s0:s0 + 4 * SR], 300.0, 3500.0)
        w = bandpass_fft(mic[s0 + lag - pad:s0 + lag + 4 * SR + pad], 300.0, 3500.0)
        n2 = 1 << (len(u) + len(w) - 1).bit_length()
        c2 = np.fft.irfft(np.fft.rfft(w, n2) * np.fft.rfft(u, n2).conj(), n2)
        d = int(np.argmax(c2[:2 * pad + 1]))
        xs.append(s0 + 2 * SR)
        ys.append(s0 + 2 * SR + lag + d - pad)
    slope, intercept = np.polyfit(xs, ys, 1)
    L_eval = end_p - start_p
    m_al = slice_lagrange(mic, float(intercept), float(slope), float(start_p), L_eval)

    def eval_signal(pred_full: np.ndarray) -> dict:
        p_al = pred_full[start_p:end_p]
        bands_out = {}
        diffs = []
        for lo, hi in OCTAVE_BANDS:
            af = bandpass_fft(p_al, lo, hi)
            bf = bandpass_fft(m_al, lo, hi)
            wf_r = float(np.dot(af, bf) / math.sqrt(float(np.dot(af, af)) * float(np.dot(bf, bf)) + 1e-30))
            ea = _rms_envelope(af)
            eb = _rms_envelope(bf)
            ea0 = ea - np.mean(ea)
            eb0 = eb - np.mean(eb)
            env_r = float(np.dot(ea0, eb0) / math.sqrt(float(np.dot(ea0, ea0)) * float(np.dot(eb0, eb0)) + 1e-30))
            pa_db = _db10(float(np.mean(af * af)))
            pb_db = _db10(float(np.mean(bf * bf)))
            diff_db = pa_db - pb_db
            diffs.append(diff_db)
            bands_out[f'{lo}-{hi}'] = {
                'waveform_r': round(wf_r, 4),
                'envelope_r_20ms': round(env_r, 4),
                'pred_minus_real_db': round(diff_db, 2),
            }
        med_offset_db = float(np.median(diffs))
        for k_b, v_b in bands_out.items():
            v_b['residual_after_vol_offset_db'] = round(v_b['pred_minus_real_db'] - med_offset_db, 2)
        residuals = [abs(v['residual_after_vol_offset_db']) for v in bands_out.values()]
        af_all = bandpass_fft(p_al, 56.0, 16000.0)
        bf_all = bandpass_fft(m_al, 56.0, 16000.0)
        wf_full = float(np.dot(af_all, bf_all) / math.sqrt(float(np.dot(af_all, af_all)) * float(np.dot(bf_all, bf_all)) + 1e-30))
        ea_all = _rms_envelope(af_all)
        eb_all = _rms_envelope(bf_all)
        env_full = float(np.corrcoef(ea_all, eb_all)[0, 1])
        return {
            'full_band_waveform_r': round(wf_full, 4),
            'full_band_envelope_r_20ms': round(env_full, 4),
            'median_volume_offset_db': round(med_offset_db, 2),
            'max_abs_octave_residual_db': round(max(residuals), 2),
            'rms_octave_residual_db': round(math.sqrt(sum(r * r for r in residuals) / len(residuals)), 2),
            'octaves': bands_out,
        }

    return {
        'cpab': str(Path(cpab_path).resolve()),
        'mic_wav': str(Path(mic_wav_path).resolve()),
        'manifest': str(Path(manifest_path).resolve()),
        'aligned_seconds': round(L_eval / float(SR), 2),
        'coarse_lag_samples': int(lag),
        'clock_drift_ppm': round((float(slope) - 1.0) * 1e6, 2),
        'full_8ch': eval_signal(y_full),
        'ablation_LR_only': eval_signal(y_lr),
        'ablation_LRC_only': eval_signal(y_lrc),
    }


# ---------------------------------------------------------------------------
# 4. Decompose measured cabin transfer vs J525 5.1.2 electronics
# ---------------------------------------------------------------------------

def decompose_cabin_vs_amp(
    manifest_path: Path,
    *,
    height_db: float = 0.0,
    audit_path: Path | None = None,
) -> dict:
    """Separate J525 5.1.2 electrical EQ/delay from pure speaker+cabin acoustics."""
    irs, meta = load_measured_manifest(manifest_path)
    elec = J525ElectronicModel('patched_512', height_db=height_db, audit_path=audit_path)

    nfft = 16384
    freqs = np.fft.rfftfreq(nfft, 1.0 / SR)
    pre_n = int(meta['pre_delay_samples'])
    P_elec = elec.electrical_power_response(freqs)  # [8, F]

    # Reference electrical DSP delay of L mid+tweeter (cfg00)
    d_ref_ms = elec.circuit_delay_samples[0] * 1000.0 / SR
    l_peak_ms = float(meta['responses']['L']['peak_ms'])

    # Compute L reference ratio at 500-2000 Hz so acoustic residual is expressed in dB rel to L midband
    h_L = irs['L'][:, 0]
    H_L = np.fft.rfft(h_L, nfft)
    mid_mask = (freqs >= 500.0) & (freqs <= 2000.0)
    ref_scale_db = _db10(float(np.mean(np.abs(H_L[mid_mask]) ** 2)) / (float(np.mean(P_elec[0, mid_mask])) + 1e-30))

    per_channel = {}
    for ci, ch in enumerate(CH_512):
        rec = meta['responses'][ch]
        lo, hi = rec['sweep_band_hz']
        h = irs[ch][:, 0]
        H_m = np.fft.rfft(h, nfft)
        P_m = np.abs(H_m) ** 2
        P_e = P_elec[ci]

        prim = elec.primary_circuits_for_input(ci)
        # Earliest primary circuit DSP delay (mid/tweeter or sub)
        dsp_ms = min(elec.circuit_delay_samples[o] for o in prim) * 1000.0 / SR if prim else 0.0
        dsp_rel_L_ms = dsp_ms - d_ref_ms
        meas_rel_L_ms = float(rec['peak_ms']) - l_peak_ms
        acoustic_delay_rel_L_ms = meas_rel_L_ms - dsp_rel_L_ms

        bands = {}
        for blo, bhi in AUDIT_BANDS:
            # Only report bands meaningfully inside the channel's swept range
            if bhi <= lo * 1.05 or blo >= hi / 1.05:
                continue
            mask = (freqs >= max(blo, lo * 1.05)) & (freqs <= min(bhi, hi / 1.05))
            if not np.any(mask):
                continue
            em = float(np.mean(P_m[mask]))
            ee = float(np.mean(P_e[mask]))
            meas_db = _db10(em)
            elec_db = _db10(ee)
            acoust_db = (meas_db - elec_db) - ref_scale_db if ee > 1e-12 else None
            bands[f'{blo}-{bhi}'] = {
                'measured_db': round(meas_db, 2),
                'elec_model_db': round(elec_db, 2),
                'acoustic_residual_db': round(acoust_db, 2) if acoust_db is not None else None,
            }

        per_channel[ch] = {
            'primary_circuits': [elec.circuit_labels[o] for o in prim],
            'sweep_band_hz': [lo, hi],
            'measured_peak_rel_L_ms': round(meas_rel_L_ms, 3),
            'dsp_delay_rel_L_ms': round(dsp_rel_L_ms, 3),
            'pure_acoustic_delay_rel_L_ms': round(acoustic_delay_rel_L_ms, 3),
            'apparent_path_delta_m': round(acoustic_delay_rel_L_ms * 0.343, 3),
            'peak_polarity': rec['peak_polarity'],
            'bands': bands,
        }

    return {
        'seat': meta['capture']['seat'],
        'state': meta['capture']['state'],
        'height_db_model': height_db,
        'reference_L_500_2000_offset_db': round(ref_scale_db, 2),
        'channels': per_channel,
    }


# ---------------------------------------------------------------------------
# 5. Audit 8ch renders (ON vs OFF) directly at real measured seats
# ---------------------------------------------------------------------------

def audit_render_at_seats(
    pcm8_on: np.ndarray,
    pcm8_off: np.ndarray,
    seat_manifests: dict[str, Path],
) -> dict:
    """Evaluate ON vs OFF 8ch renders at real measured seats (D, P, ...)."""
    results = {}
    for seat_name, mpath in seat_manifests.items():
        y_on, meta = render_measured_512(pcm8_on, mpath)
        y_off, _ = render_measured_512(pcm8_off, mpath)
        irs, _ = load_measured_manifest(mpath)
        n = min(len(y_on), len(y_off))
        y_on = y_on[:n, 0]
        y_off = y_off[:n, 0]

        # Per-band ON vs OFF acoustic delta at the seat
        f = np.fft.rfftfreq(n, 1.0 / SR)
        S_on = np.abs(np.fft.rfft(y_on)) ** 2
        S_off = np.abs(np.fft.rfft(y_off)) ** 2
        band_delta = {}
        for lo, hi in AUDIT_BANDS:
            mask = (f >= lo) & (f <= hi)
            p_on = float(np.sum(S_on[mask]))
            p_off = float(np.sum(S_off[mask]))
            band_delta[f'{lo}-{hi}'] = round(_db10((p_on + 1e-30) / (p_off + 1e-30)), 2)

        # Per-group acoustic energy share in ON render (56-16000 Hz)
        groups = {
            'front_LR': (0, 1),
            'centre_C': (2,),
            'sub_LFE': (3,),
            'rear_LsRs': (4, 5),
            'height_TFLR': (6, 7),
        }
        pre_n = int(meta['pre_delay_samples'])
        group_db = {}
        total_p = float(np.mean(bandpass_fft(y_on, 56.0, 16000.0) ** 2))
        for gname, idxs in groups.items():
            yg = np.zeros(len(pcm8_on) + len(irs['L']) - 1, dtype=np.float64)
            for ci in idxs:
                yg += fft_convolve(pcm8_on[:, ci], irs[CH_512[ci]][:, 0])
            yg = yg[pre_n:pre_n + n]
            pg = float(np.mean(bandpass_fft(yg, 56.0, 16000.0) ** 2))
            group_db[gname] = round(_db10((pg + 1e-30) / (total_p + 1e-30)), 2)

        results[seat_name] = {
            'total_on_minus_off_db': round(
                _db10(
                    (float(np.mean(bandpass_fft(y_on, 56.0, 16000.0) ** 2)) + 1e-30)
                    / (float(np.mean(bandpass_fft(y_off, 56.0, 16000.0) ** 2)) + 1e-30)
                ),
                2,
            ),
            'band_on_minus_off_db': band_delta,
            'group_share_re_total_db': group_db,
        }
    return results


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------

def main(argv: list[str] | None = None) -> None:
    p = argparse.ArgumentParser(description='Measured 5.1.2 cabin IR extraction, validation, and audit.')
    sub = p.add_subparsers(dest='cmd', required=True)

    pe = sub.add_parser('extract', help='Extract 8ch 48 kHz IR manifest from raw cabin-lab WAV')
    pe.add_argument('mic_wav', type=Path)
    pe.add_argument('out_dir', type=Path)
    pe.add_argument('--signals', type=Path, required=True)
    pe.add_argument('--seat', required=True)
    pe.add_argument('--state', required=True)
    pe.add_argument('--cal', type=Path)
    pe.add_argument('--no-cal', action='store_true', help='Keep IR in raw uncalibrated mic domain')
    pe.add_argument('--stimulus', type=Path, help='Cabin-5.1.2.wav for same-take superposition check')
    pe.add_argument('--clock-ppm', type=float, help='Override clock drift ppm (for takes with late buffer slip)')
    pe.add_argument('--adjust', action='append', default=[], help='Per-channel gain adjust, e.g. C=-3.0')

    pv = sub.add_parser('validate-music', help='Validate manifest against paired CPAB + mic music recording')
    pv.add_argument('cpab', type=Path)
    pv.add_argument('mic_wav', type=Path)
    pv.add_argument('manifest', type=Path)
    pv.add_argument('--out', type=Path)

    pd = sub.add_parser('decompose', help='Decompose measured cabin transfer vs J525 5.1.2 electronics')
    pd.add_argument('manifest', type=Path)
    pd.add_argument('--height-db', type=float, default=0.0)
    pd.add_argument('--out', type=Path)

    pr = sub.add_parser('render', help='Convolve an 8ch WAV through a measured cabin manifest')
    pr.add_argument('input_8ch', type=Path)
    pr.add_argument('manifest', type=Path)
    pr.add_argument('output_wav', type=Path)

    pa = sub.add_parser('audit', help='Compare ON vs OFF 8ch WAVs at measured seats')
    pa.add_argument('on_wav', type=Path)
    pa.add_argument('off_wav', type=Path)
    pa.add_argument('--seat', action='append', required=True, help='NAME=PATH_TO_MANIFEST')
    pa.add_argument('--out', type=Path)

    args = p.parse_args(argv)
    if args.cmd == 'extract':
        adj = {}
        for item in args.adjust:
            k, v = item.split('=', 1)
            adj[k.strip()] = float(v)
        m = extract_ir_set(
            args.mic_wav,
            args.signals,
            args.out_dir,
            seat=args.seat,
            state=args.state,
            cal_path=args.cal,
            apply_cal=not args.no_cal,
            stimulus_wav_path=args.stimulus,
            clock_ppm_override=args.clock_ppm,
            channel_gain_adjust_db=adj,
        )
        print(json.dumps({
            'out': str(args.out_dir / 'manifest.json'),
            'clock_ppm_used': m['capture']['clock_ppm_used'],
            'marker_clock_ppm': m['capture']['marker_clock_ppm'],
            'superposition_check': m['superposition_check'],
            'warnings': m['warnings'],
        }, indent=2))
    elif args.cmd == 'validate-music':
        res = validate_music_prediction(args.cpab, args.mic_wav, args.manifest)
        txt = json.dumps(res, indent=2)
        if args.out:
            args.out.write_text(txt + '\n')
        print(txt)
    elif args.cmd == 'decompose':
        res = decompose_cabin_vs_amp(args.manifest, height_db=args.height_db)
        txt = json.dumps(res, indent=2)
        if args.out:
            args.out.write_text(txt + '\n')
        print(txt)
    elif args.cmd == 'render':
        x, sr = read_wav(args.input_8ch)
        if sr != SR:
            raise ValueError(f'Expected 48 kHz input, got {sr}')
        y, _ = render_measured_512(x, args.manifest)
        write_wav_f32(args.output_wav, y, SR)
        print(f'Rendered {args.output_wav} ({y.shape}, peak={_db20(float(np.max(np.abs(y)))):+.2f} dBFS)')
    elif args.cmd == 'audit':
        x_on, sr1 = read_wav(args.on_wav)
        x_off, sr2 = read_wav(args.off_wav)
        if sr1 != SR or sr2 != SR:
            raise ValueError('Inputs must be 48 kHz')
        seats = {}
        for spec in args.seat:
            sname, spath = spec.split('=', 1)
            seats[sname] = Path(spath)
        res = audit_render_at_seats(x_on, x_off, seats)
        txt = json.dumps(res, indent=2)
        if args.out:
            args.out.write_text(txt + '\n')
        print(txt)


if __name__ == '__main__':
    main()
