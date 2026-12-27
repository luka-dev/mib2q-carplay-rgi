#!/usr/bin/env python3
"""Unit tests for Layer 2 (cabin_lf_physics.py) and Layer 3 (cabin_3d_binaural.py)."""
from __future__ import annotations

import math
import sys
import tempfile
import unittest
from pathlib import Path
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))

from amp_512_model import CH_512, SR
from cabin_3d_binaural import (
    SPEAKERS_3D,
    _bessel_j1,
    binaural_scene_metrics,
    brown_duda_ear_hrtf,
    build_hybrid_binaural_manifest,
    compute_geometric_channel_transfers,
    piston_directivity,
)
from cabin_lf_physics import (
    DRIVER_R211_SPORTBACK_65,
    DRIVER_R21_DOOR_WOOFER,
    cabin_modes_3d,
    cabin_pressure_gain_complex,
    simulate_sealed,
    simulate_vented,
)
from cabin_measured import load_measured_manifest, sha256_file, write_wav_f64


class LFPhysicsTests(unittest.TestCase):
    def test_sealed_box_analytical_resonance_and_voltage_scaling(self):
        f = np.geomspace(15.0, 400.0, 200)
        r1 = simulate_sealed(DRIVER_R21_DOOR_WOOFER, f, vb_l=20.0, volts_rms=2.83, ql=math.inf, gamma_fill=1.0)
        r2 = simulate_sealed(DRIVER_R21_DOOR_WOOFER, f, vb_l=20.0, volts_rms=5.66, ql=math.inf, gamma_fill=1.0)
        # Ideal Fc = Fs * sqrt(1 + Vas/Vb)
        expected_fc = DRIVER_R21_DOOR_WOOFER.fs_hz * math.sqrt(1.0 + DRIVER_R21_DOOR_WOOFER.vas_l / 20.0)
        self.assertAlmostEqual(r1['fc_ideal_hz'], expected_fc, places=2)
        # Impedance peak occurs near Fc
        z_pk_f = float(f[int(np.argmax(r1['impedance_ohm']))])
        self.assertAlmostEqual(z_pk_f, expected_fc, delta=2.0)
        # Doubling voltage adds +6.0206 dB SPL and doubles cone excursion, leaves Z unchanged
        np.testing.assert_allclose(r2['spl_1m_db'] - r1['spl_1m_db'], 20.0 * math.log10(2.0), atol=1e-9)
        np.testing.assert_allclose(r2['x_peak_mm'] / r1['x_peak_mm'], 2.0, rtol=1e-9)
        np.testing.assert_allclose(r2['impedance_ohm'], r1['impedance_ohm'], rtol=1e-12)

    def test_vented_box_has_impedance_saddle_and_excursion_dip_at_fb(self):
        f = np.linspace(20.0, 140.0, 241)
        fb = 49.0
        res = simulate_vented(DRIVER_R211_SPORTBACK_65, f, vb_l=8.0, fb_hz=fb, port_area_cm2=14.0)
        # Classic bass-reflex double-hump impedance with local minimum near Fb
        z = res['impedance_ohm']
        i_fb = int(np.argmin(np.abs(f - fb)))
        self.assertLess(z[i_fb], float(np.max(z[:i_fb])))
        self.assertLess(z[i_fb], float(np.max(z[i_fb:])))
        # Cone excursion has a minimum near Fb while port velocity peaks near Fb
        i_xmin = int(np.argmin(res['x_peak_mm'][(f >= 35.0) & (f <= 65.0)]))
        f_xmin = float(f[(f >= 35.0) & (f <= 65.0)][i_xmin])
        self.assertAlmostEqual(f_xmin, fb, delta=3.0)
        # Positive group delay peak around tuning
        self.assertGreater(float(np.max(res['group_delay_ms'][(f >= 35.0) & (f <= 65.0)])), 8.0)

    def test_cabin_pressure_gain_slope_and_3d_modes(self):
        f = np.array([25.0, 50.0])
        H, f1 = cabin_pressure_gain_complex(f, cabin_vol_m3=2.85, leak_hz=0.0, cabin_len_m=2.85)
        self.assertAlmostEqual(f1, 343.0 / 5.70, places=2)
        # With zero leak, pressure gain falls at exact 12 dB/octave (20*log10(1/4) = -12.04 dB)
        diff = 20.0 * math.log10(abs(H[1]) / abs(H[0]))
        self.assertAlmostEqual(diff, -20.0 * math.log10(4.0), places=6)

        m = cabin_modes_3d(np.linspace(20.0, 200.0, 181))
        self.assertGreater(len(m['dominant_modes_le_200hz']), 3)
        self.assertAlmostEqual(m['dominant_modes_le_200hz'][0]['hz'], 343.0 / (2.0 * 2.85), delta=0.2)


class GeometricBinauralTests(unittest.TestCase):
    def test_bessel_j1_and_piston_directivity(self):
        # Known zeros/values of J1: J1(0)=0, J1(1)≈0.4400505857, J1(3.83170597)≈0, J1(10)≈0.0434727462
        vals = _bessel_j1(np.array([0.0, 1.0, 3.8317059702, 10.0]))
        self.assertAlmostEqual(vals[0], 0.0, places=12)
        self.assertAlmostEqual(vals[1], 0.4400505857, places=8)
        self.assertAlmostEqual(vals[2], 0.0, places=7)
        self.assertAlmostEqual(vals[3], 0.0434727462, places=7)
        # On-axis directivity is unity at all frequencies; off-axis rolls off at HF
        f = np.array([200.0, 10000.0])
        d_on = piston_directivity(f, 0.10, 0.0)
        d_off = piston_directivity(f, 0.10, math.radians(60.0))
        np.testing.assert_allclose(d_on, [1.0, 1.0], atol=1e-12)
        self.assertLess(d_off[1], d_off[0])

    def test_brown_duda_left_source_leads_and_is_louder_at_left_ear(self):
        f = np.linspace(100.0, 8000.0, 200)
        left_src = np.array([0.0, -1.0, 0.0])  # pure left (-y)
        HL = brown_duda_ear_hrtf(f, left_src, 'L')
        HR = brown_duda_ear_hrtf(f, left_src, 'R')
        # Ipsilateral left ear is louder than shadowed right ear at high frequency
        self.assertGreater(float(np.mean(np.abs(HL[f > 2000]))), float(np.mean(np.abs(HR[f > 2000]))) * 2.0)
        # Ipsilateral left ear leads right ear by ~0.65 ms (Woodworth: (1 + pi/2)*a/c)
        phi_diff = np.unwrap(np.angle(HL * np.conj(HR)))
        itd_est_ms = float(np.median(phi_diff[f > 500] / (2.0 * np.pi * f[f > 500]))) * 1000.0
        self.assertGreater(itd_est_ms, 0.55)
        self.assertLess(itd_est_ms, 0.80)

    def test_geometric_cabin_seat_symmetry_and_hybrid_manifest(self):
        self.assertEqual(len(SPEAKERS_3D), 20)  # 19 drivers, R211 dual-coil on cfg14 & cfg15
        f = np.linspace(50.0, 16000.0, 256)
        gD = compute_geometric_channel_transfers('D', f, height_db=0.0)
        gP = compute_geometric_channel_transfers('P', f, height_db=0.0)
        # At Driver D, L (idx 0) is louder in Left ear than Right ear; at Passenger P, R (idx 1) is louder in Right ear
        self.assertGreater(float(np.mean(np.abs(gD['H_in_ear'][0, 0]))), float(np.mean(np.abs(gD['H_in_ear'][0, 1]))))
        self.assertGreater(float(np.mean(np.abs(gP['H_in_ear'][1, 1]))), float(np.mean(np.abs(gP['H_in_ear'][1, 0]))))

        # Build a synthetic mono measured manifest and verify hybrid binaural manifest output
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            meas_dir = tmp / 'meas'
            meas_dir.mkdir()
            pre_n = 960
            ir_len = 4800
            responses = {}
            for ch in CH_512:
                h = np.zeros((ir_len, 1), dtype=np.float64)
                h[pre_n, 0] = 0.25
                p = meas_dir / f'{ch}.wav'
                write_wav_f64(p, h, SR)
                responses[ch] = {
                    'file': p.name, 'sha256': sha256_file(p), 'gain_db': 0.0,
                    'peak_ms': 0.0, 'peak_sample_from_zero': 0,
                }
            m_path = meas_dir / 'manifest.json'
            import json
            m_path.write_text(json.dumps({
                'schema_version': 1, 'sample_rate': SR, 'domain': 'most_inputs_512',
                'channels': list(CH_512), 'ir_channels': 1,
                'pre_delay_samples': pre_n, 'ir_length_samples': ir_len,
                'provenance': {'kind': 'synthetic', 'description': 'test'},
                'capture': {'seat': 'D', 'state': 'test', 'microphone_calibration': 'none', 'level_reference': 'test'},
                'responses': responses,
            }))
            hyb_dir = tmp / 'hybrid_D'
            hm = build_hybrid_binaural_manifest('D', m_path, hyb_dir, height_db=0.0)
            self.assertEqual(hm['ir_channels'], 2)
            irs, _ = load_measured_manifest(hyb_dir / 'manifest.json')
            self.assertEqual(irs['L'].shape, (ir_len, 2))
            # L channel at Driver D has positive ILD (Left ear louder) and positive ITD (Left ear leads)
            self.assertGreater(hm['binaural_channel_metrics']['L']['ild_L_minus_R_db'], 1.0)
            # LFE stays mono-coherent (ILD == 0.0 dB)
            self.assertAlmostEqual(hm['binaural_channel_metrics']['LFE']['ild_L_minus_R_db'], 0.0, places=2)

            # Binaural metrics on a mono signal -> IACC ~ 1, ILD ~ 0
            rng = np.random.default_rng(0)
            s = rng.standard_normal(SR) * 0.1
            bm = binaural_scene_metrics(np.column_stack([s, s]))
            self.assertGreater(bm['iacc_200_6000'], 0.999)
            self.assertAlmostEqual(bm['ild_L_minus_R_200_6000_db'], 0.0, places=2)


if __name__ == '__main__':
    unittest.main()
