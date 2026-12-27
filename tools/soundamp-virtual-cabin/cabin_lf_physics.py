#!/usr/bin/env python3
"""Layer 2: Low-frequency transducer, enclosure, and cabin physics (20-300 Hz).

Pure NumPy + Python stdlib. Implements textbook acoustics from first principles:
  - Thiele (1971) & Small (1972) direct-radiator sealed and vented (bass-reflex)
    lumped-element acoustic circuits (SPL, phase, group delay, impedance, Xpeak,
    port air velocity).
  - Lumped cabin pressure-zone compliance + parallel leak below the first
    longitudinal cabin mode, plus 3D rectangular-cavity modal Green's function
    (20-200 Hz) with uniform RT60 damping.
  - Direct calibration and LFE-to-front-woofer phase-summation analysis against
    real measured 2026-12-18 cabin sweeps (decompose_driver.json / passenger).

All Audi B9 driver T/S values are explicitly tagged as [lf-hypothesis] estimates
derived from SPEAKER_REFERENCE.md until physical T/S sweeps are measured.
"""
from __future__ import annotations

import argparse
import json
import math
from dataclasses import dataclass, asdict
from pathlib import Path
import numpy as np

from amp_512_model import J525ElectronicModel, SR

RHO_AIR = 1.204   # kg/m^3 at 20 C
C_SOUND = 343.0   # m/s at 20 C
P_REF = 20e-6     # Pa (0 dB SPL)


@dataclass(frozen=True)
class DriverTS:
    name: str
    fs_hz: float
    qms: float
    qes: float
    vas_l: float
    sd_cm2: float
    re_ohm: float
    le_mh: float
    xmax_mm: float
    provenance: str = 'hypothesis: estimated from SPEAKER_REFERENCE.md (unmeasured T/S)'

    def derived(self) -> dict[str, float]:
        ws = 2.0 * math.pi * self.fs_hz
        sd = self.sd_cm2 * 1e-4
        vas = self.vas_l * 1e-3
        cms = vas / (RHO_AIR * C_SOUND * C_SOUND * sd * sd)
        mms = 1.0 / (ws * ws * cms)
        rms = ws * mms / self.qms
        bl = math.sqrt(ws * mms * self.re_ohm / self.qes)
        qts = 1.0 / (1.0 / self.qms + 1.0 / self.qes)
        return {
            'sd_m2': sd,
            'cms_m_per_n': cms,
            'mms_kg': mms,
            'rms_ns_per_m': rms,
            'bl_tm': bl,
            'qts': qts,
        }


# Estimated Audi B9 S5 Sportback B&O 9VS LF drivers (explicitly [lf-hypothesis]).
DRIVER_R211_SPORTBACK_65 = DriverTS(
    name='R211 Sportback 6.5" dual-coil sub (spare-wheel box)',
    fs_hz=44.0,
    qms=4.2,
    qes=0.58,
    vas_l=11.0,
    sd_cm2=135.0,
    re_ohm=4.0,   # two 8-ohm coils driven in parallel equivalent
    le_mh=1.2,
    xmax_mm=7.5,
)

DRIVER_R21_DOOR_WOOFER = DriverTS(
    name='R21/R23 front door 4x6" woofer',
    fs_hz=58.0,
    qms=3.8,
    qes=0.72,
    vas_l=10.5,
    sd_cm2=120.0,
    re_ohm=8.0,
    le_mh=0.8,
    xmax_mm=4.5,
)


def group_delay_ms(freqs_hz: np.ndarray, H_complex: np.ndarray) -> np.ndarray:
    """Group delay -d(unwrap(angle(H))) / d(omega) in milliseconds."""
    f = np.asarray(freqs_hz, dtype=np.float64)
    w = 2.0 * np.pi * f
    phi = np.unwrap(np.angle(H_complex))
    gd_s = -np.gradient(phi, w)
    return gd_s * 1000.0


def simulate_sealed(
    drv: DriverTS,
    freqs_hz: np.ndarray,
    *,
    vb_l: float,
    volts_rms: float = 2.83,
    ql: float = 7.0,
    gamma_fill: float = 1.05,
    rs_ohm: float = 0.0,
) -> dict[str, np.ndarray | float]:
    """Sealed-enclosure direct-radiator model (Small 1972) at 1 m into 2*pi half-space."""
    f = np.asarray(freqs_hz, dtype=np.float64)
    w = 2.0 * np.pi * f
    d = drv.derived()
    sd, cms, mms, rms, bl = d['sd_m2'], d['cms_m_per_n'], d['mms_kg'], d['rms_ns_per_m'], d['bl_tm']
    re = drv.re_ohm + rs_ohm
    le = drv.le_mh * 1e-3

    ve = (vb_l * 1e-3) * gamma_fill
    cab = ve / (RHO_AIR * C_SOUND * C_SOUND)
    # Leakage resistance parallel to Cab -> acoustic impedance Zab = 1 / (1/Ral + j*w*Cab)
    fc_ideal = drv.fs_hz * math.sqrt(1.0 + (drv.vas_l * 1e-3) / ve)
    wc = 2.0 * math.pi * fc_ideal
    ral = ql / (wc * cab) if ql > 0 and math.isfinite(ql) else np.inf
    y_ab = (0.0 if math.isinf(ral) else 1.0 / ral) + 1j * w * cab
    z_ab = 1.0 / y_ab

    z_mech_drv = rms + 1j * (w * mms - 1.0 / (w * cms))
    z_mech_tot = z_mech_drv + (sd * sd) * z_ab
    z_elec_coil = re + 1j * w * le
    z_in = z_elec_coil + (bl * bl) / z_mech_tot

    i_rms = volts_rms / z_in
    v_cone = (bl * i_rms) / z_mech_tot          # m/s RMS
    u_cone = v_cone * sd                         # volume velocity m^3/s RMS
    # 1 m into 2*pi half-space monopole: p = j*w*rho*U / (2*pi*r)
    p_1m = 1j * w * RHO_AIR * u_cone / (2.0 * math.pi * 1.0)
    spl_db = 20.0 * np.log10(np.maximum(np.abs(p_1m), 1e-18) / P_REF)
    x_peak_mm = (math.sqrt(2.0) * np.abs(v_cone) / w) * 1000.0
    power_w = drv.re_ohm * (np.abs(i_rms) ** 2)

    return {
        'freqs_hz': f,
        'fc_ideal_hz': round(fc_ideal, 2),
        'p_complex_1m': p_1m,
        'spl_1m_db': spl_db,
        'phase_deg': np.degrees(np.angle(p_1m)),
        'group_delay_ms': group_delay_ms(f, p_1m),
        'impedance_ohm': np.abs(z_in),
        'x_peak_mm': x_peak_mm,
        'x_ratio': x_peak_mm / drv.xmax_mm,
        'power_w': power_w,
    }


def simulate_vented(
    drv: DriverTS,
    freqs_hz: np.ndarray,
    *,
    vb_l: float,
    fb_hz: float,
    port_area_cm2: float = 16.0,
    volts_rms: float = 2.83,
    ql: float = 7.0,
    qp: float = 15.0,
    gamma_fill: float = 1.05,
    rs_ohm: float = 0.0,
) -> dict[str, np.ndarray | float]:
    """Bass-reflex (vented) 2-DOF model (Thiele 1971 / Small 1973) at 1 m into 2*pi."""
    f = np.asarray(freqs_hz, dtype=np.float64)
    w = 2.0 * np.pi * f
    d = drv.derived()
    sd, cms, mms, rms, bl = d['sd_m2'], d['cms_m_per_n'], d['mms_kg'], d['rms_ns_per_m'], d['bl_tm']
    re = drv.re_ohm + rs_ohm
    le = drv.le_mh * 1e-3

    ve = (vb_l * 1e-3) * gamma_fill
    cab = ve / (RHO_AIR * C_SOUND * C_SOUND)
    wb = 2.0 * math.pi * fb_hz
    m_ap = 1.0 / (wb * wb * cab)                 # acoustic mass of port air
    r_ap = wb * m_ap / qp if qp > 0 and math.isfinite(qp) else 0.0
    r_al = ql / (wb * cab) if ql > 0 and math.isfinite(ql) else np.inf

    # Parallel box compliance + leakage + port branch seen by rear of cone
    y_box = (0.0 if math.isinf(r_al) else 1.0 / r_al) + 1j * w * cab
    z_port = r_ap + 1j * w * m_ap
    y_port = 1.0 / z_port
    z_ab = 1.0 / (y_box + y_port)

    z_mech_drv = rms + 1j * (w * mms - 1.0 / (w * cms))
    z_mech_tot = z_mech_drv + (sd * sd) * z_ab
    z_elec_coil = re + 1j * w * le
    z_in = z_elec_coil + (bl * bl) / z_mech_tot

    i_rms = volts_rms / z_in
    v_cone = (bl * i_rms) / z_mech_tot
    u_cone = v_cone * sd                         # outward front cone volume velocity
    # Rear of cone drives box pressure p_box = u_cone * z_ab -> outward port volume velocity u_port = -p_box / z_port
    # Sign convention: at low freq below Fb, port is out of phase with front of cone (u_tot = u_cone + u_port cancels);
    # above Fb, port reverses phase and reinforces u_cone!
    p_box = u_cone * z_ab
    u_port = -p_box / z_port
    u_tot = u_cone + u_port

    p_1m = 1j * w * RHO_AIR * u_tot / (2.0 * math.pi * 1.0)
    spl_db = 20.0 * np.log10(np.maximum(np.abs(p_1m), 1e-18) / P_REF)
    x_peak_mm = (math.sqrt(2.0) * np.abs(v_cone) / w) * 1000.0
    port_area_m2 = port_area_cm2 * 1e-4
    port_vel_peak_ms = math.sqrt(2.0) * np.abs(u_port) / port_area_m2
    port_len_eff_cm = (m_ap * port_area_m2 / RHO_AIR) * 100.0
    power_w = drv.re_ohm * (np.abs(i_rms) ** 2)

    return {
        'freqs_hz': f,
        'fb_hz': float(fb_hz),
        'port_len_eff_cm': round(port_len_eff_cm, 2),
        'p_complex_1m': p_1m,
        'spl_1m_db': spl_db,
        'phase_deg': np.degrees(np.angle(p_1m)),
        'group_delay_ms': group_delay_ms(f, p_1m),
        'impedance_ohm': np.abs(z_in),
        'x_peak_mm': x_peak_mm,
        'x_ratio': x_peak_mm / drv.xmax_mm,
        'port_vel_peak_ms': port_vel_peak_ms,
        'power_w': power_w,
    }


def cabin_pressure_gain_complex(
    freqs_hz: np.ndarray,
    *,
    cabin_vol_m3: float = 2.85,
    leak_hz: float = 18.0,
    cabin_len_m: float = 2.85,
) -> tuple[np.ndarray, float]:
    """Lumped cabin compliance pressure gain relative to 1 m half-space monopole.

    Valid strictly below first longitudinal mode f1 = c / (2 * L_cabin).
    Returns (complex transfer ratio H_cabin(f), f1_hz).
    """
    f = np.asarray(freqs_hz, dtype=np.float64)
    w = 2.0 * np.pi * f
    w_leak = 2.0 * np.pi * leak_hz
    f1_hz = C_SOUND / (2.0 * cabin_len_m)
    # In pressure zone: p_cabin = (rho*c^2 / V) * U / (j*w + w_leak)
    # 1 m half-space monopole: p_1m = j*w*rho*U / (2*pi)
    # Ratio H = p_cabin / p_1m = (2*pi*c^2 / V) / (j*w * (j*w + w_leak))
    H = (2.0 * np.pi * C_SOUND * C_SOUND / cabin_vol_m3) / (1j * w * (1j * w + w_leak))
    return H, f1_hz


def cabin_modes_3d(
    freqs_hz: np.ndarray,
    *,
    dims_m: tuple[float, float, float] = (2.85, 1.48, 1.18),
    src_m: tuple[float, float, float] = (0.20, 0.74, 0.25),
    mic_m: tuple[float, float, float] = (1.75, 0.37, 0.90),
    rt60_s: float = 0.22,
    max_order: int = 4,
) -> dict:
    """3D rigid-wall damped modal transfer (20-200 Hz) for a cabin-sized cavity."""
    Lx, Ly, Lz = dims_m
    V = Lx * Ly * Lz
    f = np.asarray(freqs_hz, dtype=np.float64)
    w = 2.0 * np.pi * f
    delta = 3.0 * math.log(10.0) / rt60_s   # modal decay rate 1/s

    H = np.zeros(len(f), dtype=np.complex128)
    modes = []
    for nx in range(max_order + 1):
        for ny in range(max_order + 1):
            for nz in range(max_order + 1):
                if nx == ny == nz == 0:
                    continue
                fn = (C_SOUND / 2.0) * math.sqrt((nx / Lx) ** 2 + (ny / Ly) ** 2 + (nz / Lz) ** 2)
                if fn > 260.0:
                    continue
                wn = 2.0 * np.pi * fn
                eps = (1.0 if nx == 0 else 2.0) * (1.0 if ny == 0 else 2.0) * (1.0 if nz == 0 else 2.0)
                psi_s = (
                    math.cos(nx * math.pi * src_m[0] / Lx)
                    * math.cos(ny * math.pi * src_m[1] / Ly)
                    * math.cos(nz * math.pi * src_m[2] / Lz)
                )
                psi_r = (
                    math.cos(nx * math.pi * mic_m[0] / Lx)
                    * math.cos(ny * math.pi * mic_m[1] / Ly)
                    * math.cos(nz * math.pi * mic_m[2] / Lz)
                )
                # Modal Green's function (scaled relative to free-space 1 m monopole)
                H += (eps * psi_s * psi_r / V) * (C_SOUND * C_SOUND) / ((wn * wn - w * w) + 2j * delta * w)
                if fn <= 200.0 and abs(psi_s * psi_r) > 0.15:
                    modes.append({
                        'n': [nx, ny, nz],
                        'hz': round(fn, 1),
                        'coupling': round(psi_s * psi_r, 3),
                    })
    modes.sort(key=lambda m: m['hz'])
    return {
        'dims_m': list(dims_m),
        'volume_m3': round(V, 2),
        'rt60_s': rt60_s,
        'dominant_modes_le_200hz': modes[:12],
        'H_modal': H,
    }


def analyze_lfe_front_phase_summation(
    driver_manifest_path: Path,
    *,
    lead_samples_grid: tuple[int, ...] = (0, 200, 350, 500, 700, 960, 1200, 1440),
) -> dict:
    """Measure real-car LFE vs L+R bass phase summation using 2026-12-18 measured IRs!

    Uses the actual deconvolved 48 kHz impulse responses for L, R, and LFE from
    driver_manifest_path to compute how SCENE's LFE assist (65 Hz LR4 LP + lead
    samples) sums with L+R in the real Audi S5 Sportback at 35-90 Hz!
    """
    from cabin_measured import load_measured_manifest

    irs, meta = load_measured_manifest(driver_manifest_path)
    hL = irs['L'][:, 0]
    hR = irs['R'][:, 0]
    hLFE = irs['LFE'][:, 0]

    nfft = 16384
    freqs = np.fft.rfftfreq(nfft, 1.0 / SR)
    HL = np.fft.rfft(hL, nfft)
    HR = np.fft.rfft(hR, nfft)
    HLFE = np.fft.rfft(hLFE, nfft)
    H_front = 0.5 * (HL + HR)

    # Exact 65 Hz LR4 low-pass complex response (two cascaded 2nd-order Butterworth LP)
    fc = 65.0
    s = 1j * freqs / fc
    H_bw2 = 1.0 / (s * s + math.sqrt(2.0) * s + 1.0)
    H_lr4 = H_bw2 * H_bw2
    lfe_gain = 11585.0 / 32768.0  # compiled SCENE LFE Q15 gain (~0.3535)

    # Check phase difference and summation gain across 40-80 Hz for each LFE lead
    band = (freqs >= 40.0) & (freqs <= 80.0)
    f_b = freqs[band]
    # Group delay of measured LFE vs measured front (L+R) in 45-75 Hz
    gd_front = group_delay_ms(freqs, H_front)
    gd_lfe = group_delay_ms(freqs, HLFE)
    gd_band = (freqs >= 48.0) & (freqs <= 72.0)

    sweep_results = []
    p_front_only = float(np.sum(np.abs(H_front[band]) ** 2))
    for lead in lead_samples_grid:
        H_assist = H_lr4 * lfe_gain * np.exp(+2j * np.pi * freqs * lead / SR) * HLFE
        H_sum = H_front + H_assist
        p_sum = float(np.sum(np.abs(H_sum[band]) ** 2))
        p_incoh = float(np.sum(np.abs(H_front[band]) ** 2 + np.abs(H_assist[band]) ** 2))
        # Phase alignment cos(angle(H_assist) - angle(H_front)) weighted by product amplitude
        w_mag = np.abs(H_front[band]) * np.abs(H_assist[band])
        cos_phi = np.real(H_front[band] * np.conj(H_assist[band])) / (w_mag + 1e-30)
        mean_cos = float(np.sum(cos_phi * w_mag) / (np.sum(w_mag) + 1e-30))
        phase_deg = math.degrees(math.acos(max(-1.0, min(1.0, mean_cos))))
        sweep_results.append({
            'lead_samples': int(lead),
            'lead_ms': round(lead * 1000.0 / SR, 2),
            'mean_phase_err_40_80_deg': round(phase_deg, 1),
            'coherent_vs_incoherent_db': round(10.0 * math.log10((p_sum + 1e-30) / (p_incoh + 1e-30)), 2),
            'sum_vs_front_only_db': round(10.0 * math.log10((p_sum + 1e-30) / (p_front_only + 1e-30)), 2),
        })

    # Also build theoretical R211 vented box + J525 LFE filter group-delay breakdown
    sub_sim = simulate_vented(DRIVER_R211_SPORTBACK_65, freqs[1:], vb_l=8.0, fb_hz=49.0, port_area_cm2=14.0)
    elec = J525ElectronicModel('patched_512')
    H_elec_sub = elec.response(freqs[1:], include_delay=True)[14, 3]
    gd_elec_sub = group_delay_ms(freqs[1:], H_elec_sub)
    gd_elec_fl = group_delay_ms(freqs[1:], elec.response(freqs[1:], include_delay=True)[12, 0])
    f1 = freqs[1:]
    b55 = (f1 >= 48.0) & (f1 <= 65.0)
    sub_box_gd_ms = float(np.median(sub_sim['group_delay_ms'][b55]))
    j525_lfe_gd_delta_ms = float(np.median((gd_elec_sub - gd_elec_fl)[b55]))
    trunk_flight_ms = 2.25 / C_SOUND * 1000.0

    # Check cabin gain model at 40-80 Hz
    H_cab, f_mode1 = cabin_pressure_gain_complex(f1, cabin_vol_m3=2.85, leak_hz=18.0, cabin_len_m=2.85)
    cab_gain_55 = float(20.0 * math.log10(np.abs(H_cab[np.argmin(np.abs(f1 - 55.0))])))

    return {
        'seat': meta['capture']['seat'],
        'measured_lfe_peak_rel_L_ms': round(
            float(meta['responses']['LFE']['peak_ms']) - float(meta['responses']['L']['peak_ms']), 2
        ),
        'measured_gd_median_48_72hz_ms': {
            'front_LR': round(float(np.median(gd_front[gd_band])), 2),
            'LFE': round(float(np.median(gd_lfe[gd_band])), 2),
            'LFE_minus_front': round(float(np.median((gd_lfe - gd_front)[gd_band])), 2),
        },
        'physics_gd_budget_48_65hz_ms': {
            'j525_lfe_crossover_plus_delay_vs_fl_woofer': round(j525_lfe_gd_delta_ms, 2),
            'r211_8L_br_49hz_enclosure_gd': round(sub_box_gd_ms, 2),
            'trunk_to_driver_flight_2_25m': round(trunk_flight_ms, 2),
            'total_predicted_lfe_lag_ms': round(j525_lfe_gd_delta_ms + sub_box_gd_ms + trunk_flight_ms, 2),
            'cabin_gain_at_55hz_model_db': round(cab_gain_55, 2),
            'first_longitudinal_mode_hz': round(f_mode1, 1),
        },
        'r211_excursion_at_2_83v_40_80hz_mm': {
            'max_x_peak_mm': round(float(np.max(sub_sim['x_peak_mm'][(f1 >= 40) & (f1 <= 80)])), 2),
            'max_port_vel_ms': round(float(np.max(sub_sim['port_vel_peak_ms'][(f1 >= 40) & (f1 <= 80)])), 2),
        },
        'scene_lfe_lead_sweep': sweep_results,
    }


def main(argv: list[str] | None = None) -> None:
    p = argparse.ArgumentParser(description='Layer 2 LF transducer/enclosure/cabin physics & LFE phase audit.')
    p.add_argument('driver_manifest', type=Path, help='Measured 5.1.2 manifest (e.g. driver_512_cal/manifest.json)')
    p.add_argument('--out', type=Path)
    args = p.parse_args(argv)

    res = analyze_lfe_front_phase_summation(args.driver_manifest)
    modes = cabin_modes_3d(np.linspace(20.0, 200.0, 181))
    res['cabin_modes_3d'] = {k: v for k, v in modes.items() if k != 'H_modal'}
    txt = json.dumps(res, indent=2)
    if args.out:
        args.out.write_text(txt + '\n')
    print(txt)


if __name__ == '__main__':
    main()
