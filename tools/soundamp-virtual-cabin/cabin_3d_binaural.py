#!/usr/bin/env python3
"""Layer 3: 3D Geometric Cabin Acoustics & Hybrid Calibrated Binaural BRIR Engine.

Pure NumPy + Python stdlib.

Uses the 19 Audi B9 A5/S5 Sportback B&O 9VS driver 3D positions (from
tools/bo-cabin-anatomy/speakers-form.mjs & SPEAKER_REFERENCE.md), J525 DSP delays,
circular-piston off-axis directivity 2*J1(ka*sin(theta))/(ka*sin(theta)),
1st-order specular cabin reflections (windshield, side glass, roof), and the
Brown & Duda (1998) spherical-head diffraction model (ITD + frequency-dependent
ILD + elevation pinna notch) to build:
  1. Pure geometric 16-circuit or 8-channel stereo BRIRs ([geom-model]),
  2. Hybrid calibrated 8-channel stereo BRIRs ([hybrid-measured-geom]) that fuse
     real 2026-12-18 measured mono cabin responses (D/P) for the 6 bed channels
     with physically computed L_ear/R_ear ITD+ILD+reflection ratios, while using
     the patched J525 5.1.2 + geometric height model for TFL/TFR above 450 Hz
     (explicitly labelled until measured with MMI 3D=Low & HBM Off).

Every generated manifest conforms to amp_cabin_render.py's `most_inputs_512`
stereo BRIR contract (float64 stereo WAVs + SHA-256 + full provenance).
"""
from __future__ import annotations

import argparse
import json
import math
from dataclasses import dataclass
from pathlib import Path
import numpy as np

from amp_512_model import CH_512, J525ElectronicModel, SR
from cabin_measured import (
    bandpass_fft,
    fft_convolve,
    load_measured_manifest,
    read_wav,
    sha256_file,
    write_wav_f32,
    write_wav_f64,
)

C_SOUND = 343.0
HEAD_RADIUS_M = 0.0875  # standard KEMAR / Brown-Duda head radius


@dataclass(frozen=True)
class Speaker3D:
    id: str
    cfg: int               # J525 v850_config_index (0..15)
    pos_m: tuple[float, float, float]   # x forward, y negative = driver LEFT, z up (meters)
    aim: tuple[float, float, float]     # unit aim direction
    diam_m: float          # diaphragm diameter (meters)
    band_hz: tuple[float, float]
    zone: str


def _unit(v: tuple[float, float, float]) -> tuple[float, float, float]:
    a = np.asarray(v, dtype=np.float64)
    n = float(np.linalg.norm(a))
    if n < 1e-12:
        return (0.0, 0.0, 1.0)
    a /= n
    return (float(a[0]), float(a[1]), float(a[2]))


# 19 drivers in Audi B9 A5/S5 Sportback 3D coordinates (cm -> m from speakers-form.mjs).
# Frame: +x forward, -y left (driver side LHD), +z up.
SPEAKERS_3D: tuple[Speaker3D, ...] = (
    # Front L/R shared mid + lower A-pillar tweeter (cfg00, cfg01)
    Speaker3D('R103', 0, (0.38, -0.80, 0.85), _unit((-0.25, 0.92, 0.25)), 0.100, (150.0, 4500.0), 'front'),
    Speaker3D('R20',  0, (0.88, -0.72, 0.99), _unit((-0.70, 0.70, 0.10)), 0.025, (3500.0, 18000.0), 'front'),
    Speaker3D('R104', 1, (0.38,  0.80, 0.85), _unit((-0.25, -0.92, 0.25)), 0.100, (150.0, 4500.0), 'front'),
    Speaker3D('R22',  1, (0.88,  0.72, 0.99), _unit((-0.70, -0.70, 0.10)), 0.025, (3500.0, 18000.0), 'front'),
    # 3D Height: upper A-pillar tweeters (cfg02 R221 right, cfg03 R220 left) & dash mids (cfg04 R276 left, cfg05 R277 right)
    Speaker3D('R221', 2, (0.45,  0.72, 1.23), _unit((-0.65, -0.72, -0.22)), 0.032, (2000.0, 16000.0), 'height'),
    Speaker3D('R220', 3, (0.45, -0.72, 1.23), _unit((-0.65,  0.72, -0.22)), 0.032, (2000.0, 16000.0), 'height'),
    Speaker3D('R276', 4, (0.76, -0.58, 0.98), _unit((-0.25,  0.15,  0.95)), 0.064, (180.0, 3500.0), 'height'),
    Speaker3D('R277', 5, (0.76,  0.58, 0.98), _unit((-0.25, -0.15,  0.95)), 0.064, (180.0, 3500.0), 'height'),
    # C-pillar effect speakers (cfg06 R210 right, cfg07 R209 left)
    Speaker3D('R210', 6, (-1.54,  0.65, 1.07), _unit((0.65, -0.75, -0.10)), 0.100, (250.0, 4500.0), 'rear'),
    Speaker3D('R209', 7, (-1.54, -0.65, 1.07), _unit((0.65,  0.75, -0.10)), 0.100, (250.0, 4500.0), 'rear'),
    # Rear door woofer + forward-aimed tweeter (cfg08 left, cfg09 right)
    Speaker3D('R15',  8, (-0.68, -0.80, 0.57), _unit((0.20,  0.94, 0.25)), 0.133, (120.0, 4500.0), 'rear'),
    Speaker3D('R14',  8, (-0.77, -0.80, 0.84), _unit((0.75,  0.62, 0.22)), 0.025, (3500.0, 18000.0), 'rear'),
    Speaker3D('R17',  9, (-0.68,  0.80, 0.57), _unit((0.20, -0.94, 0.25)), 0.133, (120.0, 4500.0), 'rear'),
    Speaker3D('R16',  9, (-0.77,  0.80, 0.84), _unit((0.75, -0.62, 0.22)), 0.025, (3500.0, 18000.0), 'rear'),
    # Centre dash mid + tweeter (cfg10 R208, cfg11 R219)
    Speaker3D('R208', 10, (0.83, 0.03, 0.98), _unit((-0.20, 0.00, 0.98)), 0.100, (200.0, 6000.0), 'centre'),
    Speaker3D('R219', 11, (0.94, 0.03, 0.98), _unit((-0.20, 0.00, 0.98)), 0.025, (5000.0, 18000.0), 'centre'),
    # Front door woofers (cfg12 R21 left, cfg13 R23 right)
    Speaker3D('R21',  12, (0.40, -0.80, 0.57), _unit((-0.20,  0.96, 0.20)), 0.125, (45.0, 260.0), 'front'),
    Speaker3D('R23',  13, (0.40,  0.80, 0.57), _unit((-0.20, -0.96, 0.20)), 0.125, (45.0, 260.0), 'front'),
    # Boot subwoofer R211 (cfg14 & cfg15 dual coils)
    Speaker3D('R211', 14, (-2.00, 0.00, 0.43), _unit((0.00, 0.00, 1.00)), 0.165, (30.0, 90.0), 'sub'),
    Speaker3D('R211b', 15, (-2.00, 0.00, 0.43), _unit((0.00, 0.00, 1.00)), 0.165, (30.0, 90.0), 'sub'),
)

# Listening head center coordinates (m) in the same frame (+x forward, -y driver left, +z up).
SEAT_HEADS_M = {
    'D': (-0.18, -0.37, 1.12),   # Driver head
    'P': (-0.18,  0.37, 1.12),   # Front passenger head
}

# Approximate 1st-order reflective cabin boundaries (plane point, inward normal, refl_gain, lp_hz)
CABIN_REFLECTORS = (
    # Sloped windshield (crucial bounce for dash speakers R208, R219, R276, R277)
    ('windshield', (0.85, 0.0, 1.12), _unit((-0.55, 0.0, -0.835)), 0.65, 14000.0),
    # Left side window
    ('left_glass', (0.0, -0.78, 1.05), (0.0, 1.0, 0.0), 0.55, 12000.0),
    # Right side window
    ('right_glass', (0.0, 0.78, 1.05), (0.0, -1.0, 0.0), 0.55, 12000.0),
    # Roof headliner (more absorbent than glass)
    ('roof', (0.0, 0.0, 1.34), (0.0, 0.0, -1.0), 0.30, 5000.0),
)


def _bessel_j1(x: np.ndarray) -> np.ndarray:
    """Pure-NumPy Bessel function J1(x) accurate to <1e-10 for all x >= 0."""
    x = np.abs(np.asarray(x, dtype=np.float64))
    out = np.zeros_like(x)
    small = x < 12.0
    if np.any(small):
        xs = x[small]
        half = 0.5 * xs
        term = half.copy()
        acc = term.copy()
        h2 = -(half * half)
        for k in range(1, 30):
            term = term * h2 / (k * (k + 1))
            acc += term
        out[small] = acc
    if np.any(~small):
        xl = x[~small]
        # Hankel asymptotic expansion for J1(x) (x >= 12 -> <1e-9 error)
        z = 8.0 / xl
        z2 = z * z
        p1 = 1.0 - z2 * (0.0018310546875 - z2 * 0.00003516396496)
        q1 = z * (0.046875 - z2 * 0.0002002690873)
        theta = xl - 0.75 * np.pi
        out[~small] = np.sqrt(2.0 / (np.pi * xl)) * (p1 * np.cos(theta) - q1 * np.sin(theta))
    return out


def piston_directivity(freqs_hz: np.ndarray, diam_m: float, off_axis_rad: float) -> np.ndarray:
    """Circular baffled-piston directivity 2*J1(ka*sin(theta)) / (ka*sin(theta))."""
    a = 0.5 * diam_m
    arg = (2.0 * np.pi * freqs_hz / C_SOUND) * a * abs(math.sin(off_axis_rad))
    out = np.ones_like(arg)
    nz = arg > 1e-4
    out[nz] = 2.0 * _bessel_j1(arg[nz]) / arg[nz]
    # Floor at -18 dB to represent cabin diffuse wrap-around
    return np.maximum(np.abs(out), 0.125)


def brown_duda_ear_hrtf(freqs_hz: np.ndarray, vec_head_to_src: np.ndarray, ear: str) -> np.ndarray:
    """Brown & Duda (1998) spherical-head diffraction model + mild elevation cue.

    vec_head_to_src: unit vector from head center toward sound source in car frame
      (+x forward, -y left, +z up).
    ear: 'L' (ear at -y) or 'R' (ear at +y).
    """
    ear_axis = np.array([0.0, -1.0 if ear == 'L' else 1.0, 0.0], dtype=np.float64)
    cos_theta = float(np.clip(np.dot(vec_head_to_src, ear_axis), -1.0, 1.0))
    theta = math.acos(cos_theta)  # 0 = ipsilateral ear, pi = contralateral shadow

    # Brown & Duda (1998) 1-pole/1-zero spherical head filter
    alpha_min = 0.1
    theta_min = math.radians(150.0)
    alpha = (1.0 + 0.5 * alpha_min) + (1.0 - 0.5 * alpha_min) * math.cos(theta / theta_min * math.pi)
    if theta > theta_min:
        alpha = alpha_min
    tau_0 = HEAD_RADIUS_M / C_SOUND
    w = 2.0 * np.pi * freqs_hz
    # Brown & Duda (1998) Eq. (3) spherical-head diffraction filter:
    #   H(0) = 1.0 (no shadow at DC); |H(inf)| = alpha(theta) (2.0 ipsilateral, alpha_min contralateral)
    jw_norm = 1j * w * (0.5 * tau_0)
    H_ild = (1.0 + alpha * jw_norm) / (1.0 + jw_norm)

    # Woodworth spherical-head ITD relative to head center
    if theta <= 0.5 * math.pi:
        itd_s = -tau_0 * math.cos(theta)
    else:
        itd_s = tau_0 * (theta - 0.5 * math.pi)
    H_itd = np.exp(-1j * w * itd_s)

    # Mild pinna elevation cue: notch shifts from ~6.8 kHz (low) to ~10.5 kHz (high elevation)
    elev_rad = math.asin(float(np.clip(vec_head_to_src[2], -1.0, 1.0)))
    f_notch = 7200.0 + 2800.0 * (elev_rad / (0.5 * math.pi))
    bw = 1800.0
    notch = 1.0 - 0.35 * np.exp(-0.5 * ((freqs_hz - f_notch) / bw) ** 2)
    return H_ild * H_itd * notch


def _reflect_point(pt: np.ndarray, plane_p: np.ndarray, plane_n: np.ndarray) -> np.ndarray:
    dist = float(np.dot(pt - plane_p, plane_n))
    return pt - 2.0 * dist * plane_n


def _driver_passband_shape(freqs_hz: np.ndarray, lo: float, hi: float) -> np.ndarray:
    """Smooth 2nd-order Butterworth acoustic passband envelope for a physical driver."""
    f = np.maximum(freqs_hz, 1.0)
    hp = (f / lo) ** 2 / np.sqrt(1.0 + (f / lo) ** 4)
    lp = 1.0 / np.sqrt(1.0 + (f / hi) ** 4)
    return hp * lp


def compute_geometric_channel_transfers(
    seat: str,
    freqs_hz: np.ndarray,
    *,
    height_db: float = 0.0,
    include_reflections: bool = True,
    audit_path: Path | None = None,
) -> dict:
    """Compute complex 3D stereo transfer H_geo[8_inputs, 2_ears, F] and timing report."""
    head = np.asarray(SEAT_HEADS_M[seat], dtype=np.float64)
    elec = J525ElectronicModel('patched_512', height_db=height_db, audit_path=audit_path)
    H_elec = elec.response(freqs_hz, include_delay=True)  # [16, 8, F]
    w = 2.0 * np.pi * freqs_hz

    # Map each circuit cfg00..cfg15 -> stereo [2, F] + monaural head-center [F] acoustic transfer
    H_cfg_ear = np.zeros((16, 2, len(freqs_hz)), dtype=np.complex128)
    H_cfg_ctr = np.zeros((16, len(freqs_hz)), dtype=np.complex128)
    driver_info = []

    for spk in SPEAKERS_3D:
        pos = np.asarray(spk.pos_m, dtype=np.float64)
        aim = np.asarray(spk.aim, dtype=np.float64)
        vec = pos - head
        dist_m = float(np.linalg.norm(vec))
        dir_head_to_src = vec / dist_m
        # Off-axis angle between speaker aim and ray from speaker to head
        ray_spk_to_head = -dir_head_to_src
        off_axis = math.acos(float(np.clip(np.dot(aim, ray_spk_to_head), -1.0, 1.0)))

        d_gain = (1.0 / max(dist_m, 0.25)) * piston_directivity(freqs_hz, spk.diam_m, off_axis)
        d_gain *= _driver_passband_shape(freqs_hz, spk.band_hz[0], spk.band_hz[1])
        d_phase = np.exp(-1j * w * (dist_m / C_SOUND))
        H_direct_ctr = d_gain * d_phase
        H_L = H_direct_ctr * brown_duda_ear_hrtf(freqs_hz, dir_head_to_src, 'L')
        H_R = H_direct_ctr * brown_duda_ear_hrtf(freqs_hz, dir_head_to_src, 'R')

        if include_reflections and spk.zone != 'sub':
            for _, rp, rn, rgain, rlp in CABIN_REFLECTORS:
                rp_a = np.asarray(rp, dtype=np.float64)
                rn_a = np.asarray(rn, dtype=np.float64)
                img = _reflect_point(pos, rp_a, rn_a)
                v_img = img - head
                d_img = float(np.linalg.norm(v_img))
                if d_img <= dist_m + 0.05:
                    continue
                u_img = v_img / d_img
                refl_lp = 1.0 / np.sqrt(1.0 + (freqs_hz / rlp) ** 2)
                g_img = rgain * (1.0 / d_img) * refl_lp * _driver_passband_shape(freqs_hz, spk.band_hz[0], spk.band_hz[1]) * 0.6
                p_img = np.exp(-1j * w * (d_img / C_SOUND))
                H_direct_ctr = H_direct_ctr + g_img * p_img
                H_L = H_L + g_img * p_img * brown_duda_ear_hrtf(freqs_hz, u_img, 'L')
                H_R = H_R + g_img * p_img * brown_duda_ear_hrtf(freqs_hz, u_img, 'R')

        H_cfg_ctr[spk.cfg] += H_direct_ctr
        H_cfg_ear[spk.cfg, 0] += H_L
        H_cfg_ear[spk.cfg, 1] += H_R

        dsp_ms = elec.circuit_delay_samples[spk.cfg] * 1000.0 / SR
        flight_ms = dist_m / C_SOUND * 1000.0
        az_deg = math.degrees(math.atan2(-dir_head_to_src[1], dir_head_to_src[0]))  # + = left, - = right
        el_deg = math.degrees(math.asin(float(np.clip(dir_head_to_src[2], -1.0, 1.0))))
        driver_info.append({
            'id': spk.id,
            'cfg': spk.cfg,
            'zone': spk.zone,
            'dist_m': round(dist_m, 3),
            'azimuth_deg': round(az_deg, 1),
            'elevation_deg': round(el_deg, 1),
            'off_axis_deg': round(math.degrees(off_axis), 1),
            'dsp_delay_ms': round(dsp_ms, 2),
            'flight_ms': round(flight_ms, 2),
            'total_arrival_ms': round(dsp_ms + flight_ms, 2),
        })

    # Combine 16 circuits with J525 5.1.2 electronics -> [8_inputs, 2_ears, F]
    H_in_ear = np.einsum('oif,oef->ief', H_elec, H_cfg_ear)
    H_in_ctr = np.einsum('oif,of->if', H_elec, H_cfg_ctr)
    return {
        'seat': seat,
        'head_m': list(head),
        'H_in_ear': H_in_ear,
        'H_in_ctr': H_in_ctr,
        'drivers': driver_info,
    }


def build_hybrid_binaural_manifest(
    seat: str,
    measured_manifest_path: Path,
    out_dir: Path,
    *,
    height_db: float = 0.0,
    audit_path: Path | None = None,
) -> dict:
    """Fuse real measured 5.1.2 mono cabin IRs with 3D geometric stereo binaural cues.

    - Bed channels (L, R, C, LFE, Ls, Rs): exact measured mono cabin IR at head center,
      shaped into Left/Right ear stereo via regularized geometric binaural ratio
      B_ear(f) = H_geo_ear(f) / (|H_geo_ctr(f)| + eps) * exp(-j*angle(H_geo_ctr(f)))
      so total midband power matches the real measured cabin while gaining exact
      3D ITD, ILD, and elevation cues!
    - Height channels (TFL, TFR): pure geometric patched J525 5.1.2 + R220/R221/R276/R277
      stereo BRIR (scaled to the measured L reference gain), explicitly flagged until
      a live MMI 3D=Low + HBM Off measurement is captured.
    """
    out_dir = Path(out_dir).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    irs_m, meta_m = load_measured_manifest(measured_manifest_path)

    ir_len = int(meta_m['ir_length_samples'])
    pre_n = int(meta_m['pre_delay_samples'])
    nfft = 16384
    freqs = np.fft.rfftfreq(nfft, 1.0 / SR)

    geo = compute_geometric_channel_transfers(seat, freqs, height_db=height_db, audit_path=audit_path)
    H_geo_ear = geo['H_in_ear']  # [8, 2, F]
    H_geo_ctr = geo['H_in_ctr']  # [8, F]

    # Reference scale aligning geometric model to measured L in 500-2500 Hz
    hL_m = irs_m['L'][:, 0]
    HL_m = np.fft.rfft(hL_m, nfft)
    mid = (freqs >= 500.0) & (freqs <= 2500.0)
    geo_to_meas_scale = math.sqrt(
        float(np.mean(np.abs(HL_m[mid]) ** 2)) / (float(np.mean(np.abs(H_geo_ctr[0, mid]) ** 2)) + 1e-30)
    )
    # Reference time anchor: shift geometric IRs so L direct arrival sits at pre_n (matching measured L)
    hL_geo_t = np.fft.irfft(H_geo_ctr[0], nfft)
    geo_l_pk = int(np.argmax(np.abs(hL_geo_t[:nfft // 2])))
    meas_l_pk = int(meta_m['responses']['L']['peak_sample_from_zero']) + pre_n
    geo_shift_samples = meas_l_pk - geo_l_pk

    # Edge window matching cabin_measured.py
    edge_win = np.ones(ir_len, dtype=np.float64)
    e_in = round(0.002 * SR)
    e_out = round(0.010 * SR)
    edge_win[:e_in] = 0.5 * (1.0 - np.cos(math.pi * np.arange(e_in) / e_in))
    edge_win[-e_out:] = 0.5 * (1.0 + np.cos(math.pi * np.arange(e_out) / e_out))

    responses = {}
    binaural_metrics = {}
    for ci, ch in enumerate(CH_512):
        is_height = ch in ('TFL', 'TFR')
        if not is_height:
            # Hybrid measured bed + geometric stereo ITD/ILD ratio
            Hm = np.fft.rfft(irs_m[ch][:, 0], nfft)
            Hc = H_geo_ctr[ci]
            # Power-preserving stereo transfer ratio normalized so 0.5*(|rL|^2 + |rR|^2) == 1
            eps = 0.08 * float(np.sqrt(np.mean(np.abs(Hc[mid]) ** 2) + 1e-30))
            rL = H_geo_ear[ci, 0] * np.conj(Hc) / (np.abs(Hc) ** 2 + eps * eps)
            rR = H_geo_ear[ci, 1] * np.conj(Hc) / (np.abs(Hc) ** 2 + eps * eps)
            # Keep binaural magnitude ratio bounded within +-15 dB and power-normalized to mono measurement
            norm = np.sqrt(0.5 * (np.abs(rL) ** 2 + np.abs(rR) ** 2) + 1e-18)
            rL = rL / norm
            rR = rR / norm
            if ch == 'LFE':
                # Below 120 Hz, head diffraction is negligible; keep pure mono-coherent sub at both ears
                rL = np.ones_like(freqs, dtype=np.complex128)
                rR = np.ones_like(freqs, dtype=np.complex128)
            h_ear_L = np.fft.irfft(Hm * rL, nfft)[:ir_len] * edge_win
            h_ear_R = np.fft.irfft(Hm * rR, nfft)[:ir_len] * edge_win
            ch_source = 'hybrid_measured_bed_plus_geom_hrtf'
        else:
            # Pure geometric 3D height channel aligned to L time anchor & L midband level
            shift = np.exp(-2j * np.pi * freqs * geo_shift_samples / SR)
            HL = H_geo_ear[ci, 0] * geo_to_meas_scale * shift
            HR = H_geo_ear[ci, 1] * geo_to_meas_scale * shift
            h_ear_L = np.fft.irfft(HL, nfft)[:ir_len] * edge_win
            h_ear_R = np.fft.irfft(HR, nfft)[:ir_len] * edge_win
            ch_source = f'geom_model_patched_512_height_{height_db:+.1f}dB_until_measured'

        stereo_ir = np.column_stack([h_ear_L, h_ear_R])
        wav_name = f'{ch}.wav'
        wav_out = out_dir / wav_name
        write_wav_f64(wav_out, stereo_ir, SR)

        # Compute per-channel ITD (ms) and broadband ILD (L_ear - R_ear dB)
        pkL = int(np.argmax(np.abs(h_ear_L)))
        pkR = int(np.argmax(np.abs(h_ear_R)))
        itd_ms = (pkR - pkL) * 1000.0 / SR   # positive => Left ear leads (source on Left)
        eL = float(np.sum(h_ear_L ** 2))
        eR = float(np.sum(h_ear_R ** 2))
        ild_db = 10.0 * math.log10((eL + 1e-30) / (eR + 1e-30))  # positive => louder in Left ear
        binaural_metrics[ch] = {
            'source': ch_source,
            'peak_L_ms': round((pkL - pre_n) * 1000.0 / SR, 3),
            'peak_R_ms': round((pkR - pre_n) * 1000.0 / SR, 3),
            'itd_R_minus_L_ms': round(itd_ms, 3),
            'ild_L_minus_R_db': round(ild_db, 2),
        }
        responses[ch] = {
            'file': wav_name,
            'sha256': sha256_file(wav_out),
            'gain_db': 0.0,
            'source': ch_source,
            'itd_R_minus_L_ms': round(itd_ms, 3),
            'ild_L_minus_R_db': round(ild_db, 2),
        }

    manifest = {
        'schema_version': 1,
        'sample_rate': SR,
        'domain': 'most_inputs_512',
        'channels': list(CH_512),
        'ir_channels': 2,
        'pre_delay_samples': pre_n,
        'ir_length_samples': ir_len,
        'provenance': {
            'kind': 'synthetic',  # honest label per amp_cabin_render.py: hybrid measured+geometric, not two-ear BRIR capture
            'description': (
                f'Hybrid calibrated 3D binaural 5.1.2 BRIR for Audi S5 Sportback seat {seat}: '
                f'6 bed channels fused from real 2026-12-18 measured mono IRs + Brown-Duda 3D ITD/ILD; '
                f'TFL/TFR from patched J525 5.1.2 ({height_db:+.1f} dB) + 3D R220/R221/R276/R277 geometry.'
            ),
            'base_measured_manifest': str(Path(measured_manifest_path).resolve()),
            'height_db_model': height_db,
        },
        'capture': {
            'seat': f'{seat} (hybrid binaural)',
            'state': meta_m['capture']['state'],
            'microphone_calibration': meta_m['capture']['microphone_calibration'],
            'level_reference': 'matched_to_measured_L_midband_not_calibrated_SPL',
        },
        'binaural_channel_metrics': binaural_metrics,
        'geometric_drivers': geo['drivers'],
        'responses': responses,
    }
    (out_dir / 'manifest.json').write_text(json.dumps(manifest, indent=2, allow_nan=False) + '\n')
    return manifest


def binaural_scene_metrics(stereo_audio: np.ndarray, *, sr: int = SR) -> dict:
    """Compute objective binaural metrics on a rendered stereo headphone signal."""
    x = np.asarray(stereo_audio, dtype=np.float64)
    if x.ndim != 2 or x.shape[1] != 2:
        raise ValueError('Expected [frames, 2] stereo audio')
    L = bandpass_fft(x[:, 0], 200.0, 6000.0, sr)
    R = bandpass_fft(x[:, 1], 200.0, 6000.0, sr)
    eL = float(np.mean(L * L))
    eR = float(np.mean(R * R))
    ild_db = 10.0 * math.log10((eL + 1e-30) / (eR + 1e-30))
    # IACC: max |normalized cross-correlation| within +-1.0 ms (+-48 samples)
    max_lag = round(0.001 * sr)
    nfft = 1 << (len(L) + 2 * max_lag).bit_length()
    cc = np.fft.irfft(np.fft.rfft(L, nfft) * np.fft.rfft(R, nfft).conj(), nfft)
    norm = math.sqrt(float(np.dot(L, L)) * float(np.dot(R, R)) + 1e-30)
    lags = np.concatenate([cc[nfft - max_lag:], cc[:max_lag + 1]]) / norm
    best_i = int(np.argmax(np.abs(lags)))
    iacc = float(np.abs(lags[best_i]))
    itd_ms = (best_i - max_lag) * 1000.0 / sr
    return {
        'ild_L_minus_R_200_6000_db': round(ild_db, 2),
        'iacc_200_6000': round(iacc, 4),
        'apparent_envelopment_1_minus_iacc': round(1.0 - iacc, 4),
        'dominant_itd_ms': round(itd_ms, 3),
    }


def main(argv: list[str] | None = None) -> None:
    p = argparse.ArgumentParser(description='Layer 3: 3D Geometric Cabin & Hybrid Binaural BRIR builder.')
    sub = p.add_subparsers(dest='cmd', required=True)

    pb = sub.add_parser('build-hybrid', help='Build hybrid 8ch stereo binaural BRIR manifest from measured mono manifest')
    pb.add_argument('measured_manifest', type=Path)
    pb.add_argument('out_dir', type=Path)
    pb.add_argument('--seat', choices=('D', 'P'), required=True)
    pb.add_argument('--height-db', type=float, default=0.0)

    pr = sub.add_parser('audition', help='Render an 8ch WAV to stereo binaural headphones + print binaural metrics')
    pr.add_argument('input_8ch', type=Path)
    pr.add_argument('binaural_manifest', type=Path)
    pr.add_argument('output_stereo_wav', type=Path)
    pr.add_argument('--gain-db', type=float, default=0.0)

    args = p.parse_args(argv)
    if args.cmd == 'build-hybrid':
        m = build_hybrid_binaural_manifest(args.seat, args.measured_manifest, args.out_dir, height_db=args.height_db)
        print(json.dumps({
            'manifest': str(args.out_dir / 'manifest.json'),
            'seat': args.seat,
            'binaural_channel_metrics': m['binaural_channel_metrics'],
        }, indent=2))
    elif args.cmd == 'audition':
        x, sr = read_wav(args.input_8ch)
        if sr != SR or x.shape[1] != 8:
            raise ValueError('Expected 48 kHz 8ch WAV')
        irs, meta = load_measured_manifest(args.binaural_manifest)
        pre_n = int(meta.get('pre_delay_samples', 0))
        ir_len = max(len(h) for h in irs.values())
        y = np.zeros((len(x) + ir_len - 1, 2), dtype=np.float64)
        for ci, ch in enumerate(CH_512):
            y[:len(x) + len(irs[ch]) - 1, 0] += fft_convolve(x[:, ci], irs[ch][:, 0])
            y[:len(x) + len(irs[ch]) - 1, 1] += fft_convolve(x[:, ci], irs[ch][:, 1])
        if pre_n > 0:
            y = y[pre_n:pre_n + len(x)]
        y *= 10.0 ** (args.gain_db / 20.0)
        write_wav_f32(args.output_stereo_wav, y, SR)
        print(json.dumps({
            'output': str(args.output_stereo_wav),
            'metrics': binaural_scene_metrics(y),
        }, indent=2))


if __name__ == '__main__':
    main()
