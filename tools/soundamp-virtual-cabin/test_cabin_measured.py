#!/usr/bin/env python3
"""Unit tests for amp_512_model.py and cabin_measured.py (pure NumPy + stdlib)."""
from __future__ import annotations

import json
import sys
import tempfile
import unittest
from pathlib import Path
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))

from amp_512_model import (
    CH_512,
    J525ElectronicModel,
    PATCHED_512_HEIGHT_DELAY_SAMPLES,
    SR,
)
from cabin_measured import (
    audit_render_at_seats,
    cabin_chirp,
    decompose_cabin_vs_amp,
    extract_ir_set,
    fft_convolve,
    load_measured_manifest,
    read_wav,
    render_measured_512,
    write_wav_f32,
    write_wav_f64,
)


class J525ElectronicModelTests(unittest.TestCase):
    def test_patched_512_matrix_isolates_bed_and_preserves_lfe(self):
        stock = J525ElectronicModel('stock_51')
        p512 = J525ElectronicModel('patched_512', height_db=0.0)
        floor = 10.0 ** (-99.0 / 20.0)
        # Front/centre crosstalk muted in patched 5.1.2
        self.assertAlmostEqual(p512.M[0, 2], floor, places=10)
        self.assertAlmostEqual(p512.M[1, 2], floor, places=10)
        self.assertAlmostEqual(p512.M[2, 0], floor, places=10)
        self.assertAlmostEqual(p512.M[2, 1], floor, places=10)
        # Rear/effect front bleed muted
        self.assertAlmostEqual(p512.M[4, 0], floor, places=10)
        self.assertAlmostEqual(p512.M[7, 1], floor, places=10)
        # Stock LFE bass management row (bus 3) preserved identically
        np.testing.assert_allclose(p512.M[3], stock.M[3], atol=1e-15)
        # Height buses 8/9 get unity at 0 dB and +1719 sample input delay
        self.assertAlmostEqual(p512.pair_b[8], 1.0, places=12)
        self.assertAlmostEqual(p512.pair_b[9], 1.0, places=12)
        self.assertEqual(p512.height_input_delay, PATCHED_512_HEIGHT_DELAY_SAMPLES)
        # R220 (cfg03) has 0 raw output delay -> total delay == 1719 samples (aligned to FL woofer cfg12)
        self.assertEqual(p512.circuit_delay_samples[3], 1719)
        self.assertEqual(p512.circuit_delay_samples[12], 1719)

    def test_height_response_scales_with_height_db_and_routes_only_to_height_circuits(self):
        m0 = J525ElectronicModel('patched_512', height_db=0.0)
        m6 = J525ElectronicModel('patched_512', height_db=6.0)
        f = np.array([500.0, 2000.0, 5000.0])
        H0 = m0.response(f, include_delay=False)
        H6 = m6.response(f, include_delay=False)
        # TFL (input 6) drives cfg03 (R220) and cfg04 (R276) only
        self.assertEqual(set(m0.primary_circuits_for_input(6)), {3, 4})
        # TFR (input 7) drives cfg02 (R221) and cfg05 (R277) only
        self.assertEqual(set(m0.primary_circuits_for_input(7)), {2, 5})
        # +6 dB height gain doubles electrical amplitude on height circuits
        np.testing.assert_allclose(np.abs(H6[3, 6]) / np.abs(H0[3, 6]), 10.0 ** (6.0 / 20.0), rtol=1e-12)


class CabinMeasuredTests(unittest.TestCase):
    def _build_synthetic_take(self, tmp: Path):
        """Synthesize an exact 8ch cabin-lab recording with known delays, gains, and clock drift."""
        # Compact signals.json matching cabin-lab layout
        parts = [{'start': 24000, 'length': 8640, 'tag': 'start', 'channels': [0]}]
        cur = 48000
        sweep_specs = [
            (0, 50, 18000), (1, 50, 18000), (2, 50, 18000), (3, 30, 120),
            (4, 50, 18000), (5, 50, 18000), (6, 180, 18000), (7, 180, 18000),
        ]
        for ch, lo, hi in sweep_specs:
            parts.append({'start': cur, 'length': 24000, 'tag': 'sweep', 'channels': [ch], 'lo': lo, 'hi': hi})
            cur += 44000
        # Add two voice slots (L and L+R) for superposition test
        rng = np.random.default_rng(7)
        voice_seg = rng.standard_normal(24000) * 0.08
        for chs in ([0], [0, 1]):
            parts.append({'start': cur, 'length': 24000, 'tag': 'voice', 'channels': chs})
            cur += 36000
        parts.append({'start': cur, 'length': 8640, 'tag': 'end', 'channels': [0]})
        total = cur + 24000

        stim = np.zeros((total, 8), dtype=np.float64)
        stim[parts[0]['start']:parts[0]['start'] + 8640, 0] = cabin_chirp(1800, 8400, 8640)
        for p in parts[1:-1]:
            if p['tag'] == 'sweep':
                stim[p['start']:p['start'] + p['length'], p['channels'][0]] = cabin_chirp(p['lo'], p['hi'], p['length'])
            elif p['tag'] == 'voice':
                for ci in p['channels']:
                    stim[p['start']:p['start'] + p['length'], ci] = voice_seg / np.sqrt(len(p['channels']))
        stim[parts[-1]['start']:parts[-1]['start'] + 8640, 0] = cabin_chirp(8400, 1800, 8640)

        # Known synthetic cabin IRs: distinct sample delays, gains, and polarities
        true_delays = {'L': 24, 'R': 72, 'C': 12, 'LFE': 600, 'Ls': 168, 'Rs': 216, 'TFL': 192, 'TFR': 144}
        true_gains = {'L': 0.50, 'R': -0.40, 'C': 0.30, 'LFE': -0.70, 'Ls': -0.25, 'Rs': 0.35, 'TFL': 0.15, 'TFR': -0.12}
        mic = np.zeros(total + 2000, dtype=np.float64)
        for ci, ch in enumerate(CH_512):
            d = true_delays[ch]
            mic[d:d + total] += stim[:, ci] * true_gains[ch]

        # Shift mic by +5000 samples lead-in
        mic_shifted = np.concatenate([np.zeros(5000), mic])
        sig_json = tmp / 'signals.json'
        sig_json.write_text(json.dumps({'8': {'name': '5.1.2', 'rate': SR, 'frames': total, 'channels': list(CH_512), 'parts': parts}}))
        stim_wav = tmp / 'stim.wav'
        mic_wav = tmp / 'mic.wav'
        write_wav_f32(stim_wav, stim, SR)
        write_wav_f32(mic_wav, mic_shifted[:, None], SR)
        return sig_json, stim_wav, mic_wav, true_delays, true_gains

    def test_wav_roundtrip_f64_and_f32(self):
        with tempfile.TemporaryDirectory() as td:
            p64 = Path(td) / 'a64.wav'
            p32 = Path(td) / 'a32.wav'
            x = np.array([[0.25, -1.5], [0.0, 2.25]], dtype=np.float64)
            write_wav_f64(p64, x, SR)
            write_wav_f32(p32, x, SR)
            y64, sr64 = read_wav(p64)
            y32, sr32 = read_wav(p32)
            self.assertEqual((sr64, sr32), (SR, SR))
            np.testing.assert_allclose(y64, x, atol=1e-15)
            np.testing.assert_allclose(y32, x, atol=1e-6)

    def test_extract_ir_recovers_delays_polarities_and_superposition(self):
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            sig_json, stim_wav, mic_wav, true_delays, true_gains = self._build_synthetic_take(tmp)
            out_dir = tmp / 'ir_out'
            manifest = extract_ir_set(
                mic_wav,
                sig_json,
                out_dir,
                seat='synthetic_D',
                state='unit_test',
                apply_cal=False,
                stimulus_wav_path=stim_wav,
            )
            self.assertEqual(manifest['warnings'], [])
            # Start marker is on L (true_delays['L'] = 24), so relative peaks are true_delays[ch] - 24
            base = true_delays['L']
            for ch in CH_512:
                rec = manifest['responses'][ch]
                expected_ms = (true_delays[ch] - base) * 1000.0 / SR
                self.assertAlmostEqual(rec['peak_ms'], expected_ms, delta=0.15, msg=f'{ch} delay mismatch')
                expected_sign = '+' if true_gains[ch] >= 0 else '-'
                self.assertEqual(rec['peak_polarity'], expected_sign, msg=f'{ch} polarity mismatch')
            # Same-take voice superposition must exceed 0.99 on clean synthetic audio
            self.assertGreater(manifest['superposition_check']['L']['waveform_r_300_3500'], 0.99)
            self.assertGreater(manifest['superposition_check']['L+R']['waveform_r_300_3500'], 0.99)

            # Tamper detection on manifest load
            (out_dir / 'L.wav').write_bytes((out_dir / 'L.wav').read_bytes() + b'\x00')
            with self.assertRaisesRegex(ValueError, 'SHA-256 mismatch'):
                load_measured_manifest(out_dir / 'manifest.json')

    def test_render_decompose_and_audit_at_seats(self):
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            sig_json, stim_wav, mic_wav, _, _ = self._build_synthetic_take(tmp)
            out_dir = tmp / 'ir_out'
            extract_ir_set(mic_wav, sig_json, out_dir, seat='D', state='unit_test', apply_cal=False)
            mpath = out_dir / 'manifest.json'

            # Decompose runs cleanly against real J525 audit JSON
            dec = decompose_cabin_vs_amp(mpath, height_db=0.0)
            self.assertEqual(dec['seat'], 'D')
            self.assertEqual(set(dec['channels']), set(CH_512))
            self.assertIn('40-80', dec['channels']['LFE']['bands'])
            self.assertNotIn('5000-10000', dec['channels']['LFE']['bands'])

            # Audit ON vs OFF (identical input -> 0.00 dB delta across every band)
            rng = np.random.default_rng(1)
            pcm8 = rng.standard_normal((SR, 8)) * 0.05
            y, _ = render_measured_512(pcm8, mpath)
            self.assertEqual(y.shape[1], 1)
            audit = audit_render_at_seats(pcm8, pcm8, {'D': mpath})
            self.assertAlmostEqual(audit['D']['total_on_minus_off_db'], 0.0, places=2)
            for v in audit['D']['band_on_minus_off_db'].values():
                self.assertAlmostEqual(v, 0.0, places=2)


if __name__ == '__main__':
    unittest.main()
