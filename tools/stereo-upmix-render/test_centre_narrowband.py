#!/usr/bin/env python3
"""Unit and sanity tests for tools/stereo-upmix-render/centre_narrowband.py."""
from __future__ import annotations

import json
from pathlib import Path
import sys
import tempfile
import unittest

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))

from centre_narrowband import (
    BAND_PARITY_ABS_LIMIT,
    POWER_FLOOR,
    RATIO_FLOOR,
    SR,
    assert_default_linear_chain,
    compare_arms,
    decompose_with_chain,
    json_float,
    measure_decomposition,
    measure_source_activity,
    run_probe,
    third_octave_bands,
)
from speaker_attack_audit import AmpChain


def _tone(n_samples: int, freq_hz: float, amp: float = 0.2, phase: float = 0.0, fs: int = SR):
    t = np.arange(n_samples, dtype=np.float64) / fs
    return amp * np.sin(2.0 * np.pi * freq_hz * t + phase)


class TestCentreNarrowband(unittest.TestCase):
    def test_third_octave_bands_range(self):
        bands = third_octave_bands()
        self.assertEqual(len(bands), 13)
        self.assertAlmostEqual(bands[0][0], 200.0)
        self.assertAlmostEqual(bands[-1][0], 3200.0)
        for fc, lo, hi in bands:
            self.assertLessEqual(fc, 4000.0 + 1e-9)
            self.assertLess(lo, fc)
            self.assertLess(fc, hi)

    def test_identical_arms_deltas_zero(self):
        n = int(1.0 * SR)
        windows = [(0.1, 0.8), (0.1, 0.3), (0.3, 0.5)]
        y_c = np.zeros((n, 16), dtype=np.float64)
        y_rest = np.zeros((n, 16), dtype=np.float64)
        y_c[:, 0] = _tone(n, 1000.0, 0.2)
        y_rest[:, 0] = _tone(n, 1000.0, 0.15, phase=0.4)
        y_c[:, 10] = _tone(n, 500.0, 0.1)
        y_rest[:, 10] = _tone(n, 500.0, 0.12)
        y_full = y_c + y_rest

        arm_a = measure_decomposition(y_full, y_c, y_rest, delay=0, windows=windows)
        arm_b = measure_decomposition(y_full.copy(), y_c.copy(), y_rest.copy(), delay=0, windows=windows)
        diff = compare_arms(arm_b, arm_a)

        active = np.isfinite(arm_a["cross_ratio"])
        self.assertTrue(np.any(active))
        np.testing.assert_allclose(diff["full_delta_dB"][arm_a["P_full"] >= POWER_FLOOR], 0.0, atol=1e-12)
        np.testing.assert_allclose(diff["cross_ratio_delta"][active], 0.0, atol=1e-12)
        np.testing.assert_allclose(diff["cancellation_dB_delta"][active], 0.0, atol=1e-12)
        # Silent circuits (e.g. circuit 2) must stay NaN (null), never fake zero.
        self.assertTrue(np.all(np.isnan(diff["full_delta_dB"][2])))
        self.assertTrue(np.all(np.isnan(diff["cross_ratio_delta"][2])))
        self.assertTrue(np.all(np.isnan(diff["cancellation_dB_delta"][2])))

    def test_analytic_antiphase_zero_vo_cross_negative_intravocal_cross(self):
        n = int(1.0 * SR)
        windows = [(0.2, 0.8)]
        y_c = np.zeros((n, 16), dtype=np.float64)
        y_rest = np.zeros((n, 16), dtype=np.float64)
        sig = _tone(n, 1000.0, 0.25)
        y_c[:, 0] = sig
        y_rest[:, 0] = -0.8 * sig
        y_voice = y_c + y_rest
        y_other = np.zeros_like(y_voice)
        y_mix = y_voice + y_other  # O = 0 => V/O cross is identically 0.

        vo_measured = measure_decomposition(y_mix, y_voice, y_other, delay=0, windows=windows)
        np.testing.assert_allclose(vo_measured["cross"], 0.0, atol=1e-15)

        intra = measure_decomposition(y_voice, y_c, y_rest, delay=0, windows=windows)
        bands = third_octave_bands()
        b_1k = min(range(len(bands)), key=lambda i: abs(bands[i][0] - 1000.0))

        p_full = intra["P_full"][0, b_1k, 0]
        p_c = intra["P_C"][0, b_1k, 0]
        p_rest = intra["P_rest"][0, b_1k, 0]
        cross = intra["cross"][0, b_1k, 0]
        direct = intra["direct_cross"][0, b_1k, 0]
        cr = intra["cross_ratio"][0, b_1k, 0]
        canc_db = intra["cancellation_dB"][0, b_1k, 0]

        self.assertLess(cross, 0.0)
        self.assertAlmostEqual(cross, direct, places=12)
        self.assertAlmostEqual(p_full, p_c + p_rest + cross, places=12)
        expected_cr = (-1.6) / (1.0 + 0.64)
        expected_db = 10.0 * np.log10(0.04 / 1.64)
        self.assertAlmostEqual(cr, expected_cr, places=5)
        self.assertAlmostEqual(canc_db, expected_db, places=4)

    def test_constructed_opposite_and_constructive_components_closure(self):
        n = int(1.0 * SR)
        windows = [(0.2, 0.8)]
        y_c = np.zeros((n, 16), dtype=np.float64)
        y_rest = np.zeros((n, 16), dtype=np.float64)
        tone_a = _tone(n, 800.0, 0.2)
        tone_b = _tone(n, 800.0, 0.15)
        # Circuit 0: exact opposite (total cancellation).
        y_c[:, 0] = tone_a
        y_rest[:, 0] = -tone_a
        # Circuit 1: exact constructive (doubled amplitude).
        y_c[:, 1] = tone_b
        y_rest[:, 1] = tone_b
        # Circuit 6: partial cancellation.
        y_c[:, 6] = tone_a
        y_rest[:, 6] = -0.5 * tone_a
        y_full = y_c + y_rest

        m = measure_decomposition(y_full, y_c, y_rest, delay=0, windows=windows)
        bands = third_octave_bands()
        b_800 = min(range(len(bands)), key=lambda i: abs(bands[i][0] - 800.0))

        self.assertLess(m["parity_max_abs"], BAND_PARITY_ABS_LIMIT)
        np.testing.assert_allclose(m["P_full"], m["P_C"] + m["P_rest"] + m["cross"], atol=1e-13)

        # Exact opposite: P_full == 0, cross_ratio == -1, cancellation_dB hits finite floor (-180 dB).
        self.assertAlmostEqual(m["P_full"][0, b_800, 0], 0.0, places=14)
        self.assertAlmostEqual(m["cross_ratio"][0, b_800, 0], -1.0, places=12)
        self.assertTrue(np.isfinite(m["cancellation_dB"][0, b_800, 0]))
        self.assertAlmostEqual(m["cancellation_dB"][0, b_800, 0], 10.0 * np.log10(RATIO_FLOOR), places=6)

        # Exact constructive: cross_ratio == +1, cancellation_dB == +10*log10(2).
        self.assertAlmostEqual(m["cross_ratio"][1, b_800, 0], 1.0, places=12)
        self.assertAlmostEqual(m["cancellation_dB"][1, b_800, 0], 10.0 * np.log10(2.0), places=6)

        # Partial opposite: cross_ratio == -1 / 1.25 = -0.8.
        self.assertAlmostEqual(m["cross_ratio"][6, b_800, 0], -0.8, places=12)

    def test_silence_undefined_ratios_null(self):
        n = int(0.8 * SR)
        windows = [(0.1, 0.3), (0.4, 0.6)]
        y_c = np.zeros((n, 16), dtype=np.float64)
        y_rest = np.zeros((n, 16), dtype=np.float64)
        # Put sub-floor noise on circuit 3 and zero on circuit 2; active rest-only on circuit 0.
        y_c[:, 3] = 1e-9
        y_rest[:, 3] = -1e-9
        y_rest[:, 0] = _tone(n, 1000.0, 0.1)
        y_full = y_c + y_rest

        m = measure_decomposition(y_full, y_c, y_rest, delay=0, windows=windows)
        for c in (2, 3):
            self.assertTrue(np.all(np.isnan(m["cross_ratio"][c])))
            self.assertTrue(np.all(np.isnan(m["cancellation_dB"][c])))
            for b in range(m["cross_ratio"].shape[1]):
                for w in range(m["cross_ratio"].shape[2]):
                    self.assertIsNone(json_float(m["cross_ratio"][c, b, w]))
                    self.assertIsNone(json_float(m["cancellation_dB"][c, b, w]))

        # When C=0 and rest is active, denominator P_C + P_rest is meaningful => 0.0 (not null).
        bands = third_octave_bands()
        b_1k = min(range(len(bands)), key=lambda i: abs(bands[i][0] - 1000.0))
        self.assertAlmostEqual(m["cross_ratio"][0, b_1k, 0], 0.0, places=12)
        self.assertAlmostEqual(m["cancellation_dB"][0, b_1k, 0], 0.0, places=12)

        # Comparison against silent reference must yield null/NaN.
        silent = measure_decomposition(np.zeros_like(y_full), np.zeros_like(y_c), np.zeros_like(y_rest), delay=0, windows=windows)
        comp = compare_arms(m, silent)
        self.assertTrue(np.all(np.isnan(comp["full_delta_dB"])))
        self.assertTrue(np.all(np.isnan(comp["cross_ratio_delta"])))
        self.assertTrue(np.all(np.isnan(comp["cancellation_dB_delta"])))
        # Ensure JSON serialization with allow_nan=False succeeds after json_float conversion.
        payload = json.dumps({"v": json_float(comp["full_delta_dB"][0, b_1k, 0])}, allow_nan=False)
        self.assertEqual(payload, '{"v": null}')

    def test_delayed_component_common_time_preserved(self):
        n = int(1.0 * SR)
        delay = 1786
        windows = [(0.2, 0.3), (0.3, 0.4)]
        y_c = np.zeros((n, 16), dtype=np.float64)
        y_rest = np.zeros((n, 16), dtype=np.float64)

        # Circuit 0 burst occupies [0.2, 0.3) in common delayed time (after front delay 1786).
        s0 = round(0.2 * SR) + delay
        s1 = round(0.3 * SR) + delay
        burst = _tone(s1 - s0, 1000.0, 0.25) * np.hanning(s1 - s0)
        y_c[s0:s1, 0] = burst

        # Circuit 8 burst is delayed by an extra 2400 samples (50 ms), spanning [0.25, 0.35).
        extra = 2400
        y_c[s0 + extra : s1 + extra, 8] = burst
        y_full = y_c + y_rest

        m = measure_decomposition(y_full, y_c, y_rest, delay=delay, windows=windows)
        bands = third_octave_bands()
        b_1k = min(range(len(bands)), key=lambda i: abs(bands[i][0] - 1000.0))

        # Common time preserved: circuit 0 is concentrated in window 0 ([0.2, 0.3)) and tiny in window 1.
        self.assertGreater(m["P_full"][0, b_1k, 0], 1e-3)
        self.assertLess(m["P_full"][0, b_1k, 1], m["P_full"][0, b_1k, 0] * 1e-2)
        # Circuit 8 was NOT per-circuit re-aligned: substantial energy lands in window 1 (>= window 0).
        self.assertGreater(m["P_full"][8, b_1k, 0], 1e-3)
        self.assertGreater(m["P_full"][8, b_1k, 1], 1e-3)
        self.assertGreater(m["P_full"][8, b_1k, 1], m["P_full"][8, b_1k, 0])

    def test_source_activity_windows_fixed_source_only(self):
        n = int(0.6 * SR)
        windows = [(0.0, 0.5), (0.0, 0.1), (0.1, 0.2), (0.2, 0.3), (0.3, 0.4)]
        src = np.zeros((n, 2), dtype=np.float64)
        # Active only in [0.1, 0.2) and [0.2, 0.3).
        src[round(0.1 * SR) : round(0.3 * SR), 0] = _tone(round(0.2 * SR), 1000.0, 0.2)
        src[round(0.1 * SR) : round(0.3 * SR), 1] = _tone(round(0.2 * SR), 1000.0, 0.2)

        act = measure_source_activity(src, windows=windows)
        self.assertEqual(act["broadband_ms"].shape, (5,))
        self.assertEqual(act["band_ms"].shape, (13, 5))
        self.assertEqual(act["active_100ms"].tolist(), [False, True, True, False])

        # Completely silent source -> no active windows.
        silent_act = measure_source_activity(np.zeros_like(src), windows=windows)
        self.assertEqual(silent_act["active_100ms"].tolist(), [False, False, False, False])

    def test_short_actual_ampchain_decomposition_sanity(self):
        chain = AmpChain()
        assert_default_linear_chain(chain)
        delay = int(chain.total_a_delay[0])
        self.assertEqual(delay, 1786)
        self.assertGreater(int(chain.total_a_delay[8]), delay)

        n = int(0.35 * SR)  # 16800 samples: > 0.2 * 48000 + 1786 = 11386
        voice6 = np.zeros((n, 6), dtype=np.float64)
        tone = _tone(n, 1000.0, 0.1)
        # Construct L=R in phase and C opposing in phase.
        voice6[:, 0] = tone
        voice6[:, 1] = tone
        voice6[:, 2] = -tone

        y_full, y_c, y_rest, closure = decompose_with_chain(chain, voice6)
        self.assertLess(closure["relative_rms"], 1e-9)

        m = measure_decomposition(y_full, y_c, y_rest, delay=delay, windows=[(0.1, 0.2)])
        bands = third_octave_bands()
        b_1k = min(range(len(bands)), key=lambda i: abs(bands[i][0] - 1000.0))

        # Unfed 3D circuits 2..5 stay exact zero / NaN ratios.
        for c in (2, 3, 4, 5):
            self.assertEqual(m["P_full"][c, b_1k, 0], 0.0)
            self.assertTrue(np.isnan(m["cross_ratio"][c, b_1k, 0]))
            self.assertTrue(np.isnan(m["cancellation_dB"][c, b_1k, 0]))

        # Fed front (0) and centre mid (10) circuits show negative cross when C opposes L+R.
        self.assertGreater(m["P_C"][0, b_1k, 0], POWER_FLOOR)
        self.assertGreater(m["P_rest"][0, b_1k, 0], POWER_FLOOR)
        self.assertLess(m["cross"][0, b_1k, 0], 0.0)
        self.assertLess(m["cross_ratio"][0, b_1k, 0], 0.0)
        self.assertGreater(m["P_C"][10, b_1k, 0], POWER_FLOOR)
        self.assertGreater(m["P_rest"][10, b_1k, 0], POWER_FLOOR)
        self.assertLess(m["cross"][10, b_1k, 0], 0.0)

    def test_run_probe_outputs_and_fresh_out_guard(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            probe_dir = root / "probes"
            probe_dir.mkdir()
            n = int(0.35 * SR)
            windows = [(0.1, 0.2), (0.1, 0.15), (0.15, 0.2)]

            tone = _tone(n, 1000.0, 0.1).astype(np.float32)
            n0 = np.zeros((n, 6), dtype=np.float32)
            n0[:, 0] = tone
            n0[:, 1] = tone
            n1 = n0.copy()
            n1[:, 2] = -0.5 * tone
            r = n0.copy()
            src = np.stack([tone, tone], axis=1)

            np.savez_compressed(
                probe_dir / "track_a.npz",
                N0_voice=n0,
                N1_voice=n1,
                R_voice=r,
                source_voice=src,
            )
            (probe_dir / "manifest.json").write_text(
                json.dumps({"tracks": ["track_a"], "models": ["N0", "N1", "R"], "sample_rate": SR})
            )

            out_dir = root / "out"
            report = run_probe(probe_dir, out_dir, windows=windows)
            self.assertTrue((out_dir / "DONE").is_file())
            self.assertTrue((out_dir / "report.json").is_file())
            self.assertTrue((out_dir / "tensors.npz").is_file())

            # Fresh --out guard must reject existing directory.
            with self.assertRaises(FileExistsError):
                run_probe(probe_dir, out_dir, windows=windows)

            loaded_report = json.loads((out_dir / "report.json").read_text())
            for key in (
                "source_hashes",
                "probe_manifest",
                "model_metadata",
                "windows_seconds",
                "bands",
                "circuit_ids",
                "ranked_diagnostic_rows",
            ):
                self.assertIn(key, loaded_report)
            self.assertEqual(loaded_report["circuit_ids"], list(range(16)))
            self.assertEqual(len(loaded_report["bands"]), 13)
            self.assertEqual(loaded_report["windows_seconds"], [list(w) for w in windows])
            self.assertIn("N1_vs_N0", loaded_report["ranked_diagnostic_rows"]["comparisons"])
            self.assertIn("N1_vs_R", loaded_report["ranked_diagnostic_rows"]["comparisons"])
            self.assertEqual(report["common_delay_samples"], 1786)

            z_out = np.load(out_dir / "tensors.npz")
            self.assertEqual(z_out["track_a__N1__P_full"].shape, (16, 13, 3))
            self.assertEqual(z_out["track_a__source_voice_broadband_ms"].shape, (3,))
            self.assertEqual(z_out["track_a__source_voice_band_ms"].shape, (13, 3))
            self.assertEqual(z_out["track_a__source_active_100ms"].shape, (2,))


if __name__ == "__main__":
    unittest.main()
