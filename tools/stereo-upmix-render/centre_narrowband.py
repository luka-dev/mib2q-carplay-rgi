#!/usr/bin/env python3
"""Intra-circuit 1/3-octave C-vs-rest electrical interference diagnostic.

Reads existing frame_probes NPZ 6-channel vocal PCM and passes full voice,
C-only voice, and remaining-5-input voice independently through the default
linear conditional J525 AmpChain (zero-state each). Measures per-circuit
13 1/3-octave band powers for 200 * 2**(k/3) <= 4000 (k=0..12: centers
200.0..3200.0 Hz, last band upper edge ~3591.9 Hz; does NOT cover 4000 Hz),
using Butterworth-2 bandpass filtering on the full clip before common-delay
window slicing.

These are conditional electrical interference diagnostics on modelled static
A-path circuits, NOT cabin acoustics, HRTF, SPL, audibility, timbre acceptance,
or pass/fail thresholds. Powers are never summed across physical circuits.
Numerical reporting floors (POWER_FLOOR, RATIO_FLOOR) only guard division/log10
and are never measured depth or audibility thresholds.
"""
from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import sys

import numpy as np
from scipy.signal import butter, sosfilt

from speaker_attack_audit import AmpChain

SR = 48000
# Numerical reporting floors ONLY (guard division and log10(0) against float/ISTFT
# noise); NEVER measured cancellation depth, audibility, or acceptance thresholds.
POWER_FLOOR = 1e-12
RATIO_FLOOR = 1e-18
CLOSURE_REL_RMS_LIMIT = 1e-9
BAND_PARITY_ABS_LIMIT = 1e-9
DEFAULT_WINDOWS = [(1.0, 5.0)] + [
    (1.0 + 0.1 * i, 1.0 + 0.1 * (i + 1)) for i in range(40)
]


def third_octave_bands(f_min: float = 200.0, f_max: float = 4000.0):
    """Return 1/3-octave (center_hz, lo_hz, hi_hz) tuples for f_min * 2^(k/3) <= f_max."""
    bands = []
    k = 0
    while True:
        fc = float(f_min * (2.0 ** (k / 3.0)))
        if fc > f_max + 1e-9:
            break
        lo = float(fc * (2.0 ** (-1.0 / 6.0)))
        hi = float(fc * (2.0 ** (1.0 / 6.0)))
        bands.append((fc, lo, hi))
        k += 1
    return bands


def make_bandpass_filters(bands=None, fs: int = SR):
    """Construct Butterworth order-2 bandpass SOS filters for each band."""
    if bands is None:
        bands = third_octave_bands()
    return [
        butter(2, (lo, hi), fs=fs, btype="bandpass", output="sos")
        for _, lo, hi in bands
    ]


def assert_default_linear_chain(chain: AmpChain) -> None:
    """Require default conditional linear AmpChain scenario only."""
    assert (
        chain.runtime is None
        and chain.complex_scenario is None
        and chain.first_b_scenario is None
        and chain.second_b_scenario is None
    ), "Only default linear conditional AmpChain scenarios are permitted"


def decompose_with_chain(chain: AmpChain, voice6: np.ndarray):
    """Process full voice, C-only, and remaining-5 inputs through zero-state AmpChain."""
    assert_default_linear_chain(chain)
    x_full = np.asarray(voice6, dtype=np.float64)
    if x_full.ndim != 2 or x_full.shape[1] != 6 or not np.isfinite(x_full).all():
        raise ValueError(f"Expected finite (N, 6) vocal PCM, got shape {x_full.shape}")

    x_c = np.zeros_like(x_full)
    x_c[:, 2] = x_full[:, 2]
    x_rest = x_full.copy()
    x_rest[:, 2] = 0.0

    y_full = chain.process(x_full, capture_stages=False)["out"]
    y_c = chain.process(x_c, capture_stages=False)["out"]
    y_rest = chain.process(x_rest, capture_stages=False)["out"]

    if not (np.isfinite(y_full).all() and np.isfinite(y_c).all() and np.isfinite(y_rest).all()):
        raise AssertionError("Non-finite AmpChain output")

    residual = y_full - y_c - y_rest
    rel_rms = float(np.sqrt(np.sum(residual**2) / (np.sum(y_full**2) + 1e-30)))
    max_abs = float(np.max(np.abs(residual)))
    if rel_rms >= CLOSURE_REL_RMS_LIMIT:
        raise AssertionError(
            f"Linear closure failed: relative_rms={rel_rms:.3e}, max_abs={max_abs:.3e}"
        )

    return y_full, y_c, y_rest, {"relative_rms": rel_rms, "max_abs": max_abs}


def _window_slices(n_samples: int, windows, delay: int, fs: int):
    slices = []
    for start, stop in windows:
        i0 = round(start * fs) + delay
        i1 = round(stop * fs) + delay
        if i0 < 0 or i1 <= i0 or i1 > n_samples:
            raise ValueError(
                f"Window ({start}, {stop}) with delay={delay} -> [{i0}, {i1}) out of range for {n_samples} samples"
            )
        slices.append(slice(i0, i1))
    return slices


def measure_decomposition(
    y_full: np.ndarray,
    y_c: np.ndarray,
    y_rest: np.ndarray,
    *,
    delay: int = 0,
    windows=None,
    bands=None,
    fs: int = SR,
    power_floor: float = POWER_FLOOR,
    ratio_floor: float = RATIO_FLOOR,
):
    """Measure per-circuit narrowband C/rest decomposition after full-clip filtering.

    All circuits share the single common alignment `delay` (no per-circuit alignment).
    Powers are never summed across circuits. Absent/silent denominators yield NaN.
    """
    y_full = np.asarray(y_full, dtype=np.float64)
    y_c = np.asarray(y_c, dtype=np.float64)
    y_rest = np.asarray(y_rest, dtype=np.float64)
    if y_full.shape != y_c.shape or y_full.shape != y_rest.shape or y_full.ndim != 2:
        raise ValueError("y_full, y_c, and y_rest must share shape (N, n_circuits)")
    if not (np.isfinite(y_full).all() and np.isfinite(y_c).all() and np.isfinite(y_rest).all()):
        raise ValueError("Non-finite input signals")

    if windows is None:
        windows = DEFAULT_WINDOWS
    if bands is None:
        bands = third_octave_bands()
    filters = make_bandpass_filters(bands, fs=fs)
    slices = _window_slices(len(y_full), windows, int(delay), fs)

    n_circuits = y_full.shape[1]
    n_bands = len(bands)
    n_windows = len(windows)
    shape = (n_circuits, n_bands, n_windows)

    p_full = np.empty(shape, dtype=np.float64)
    p_c = np.empty(shape, dtype=np.float64)
    p_rest = np.empty(shape, dtype=np.float64)
    direct_cross = np.empty(shape, dtype=np.float64)

    for b, sos in enumerate(filters):
        f_full = sosfilt(sos, y_full, axis=0)
        f_c = sosfilt(sos, y_c, axis=0)
        f_rest = sosfilt(sos, y_rest, axis=0)
        for w, sl in enumerate(slices):
            sf_full = f_full[sl, :]
            sf_c = f_c[sl, :]
            sf_rest = f_rest[sl, :]
            p_full[:, b, w] = np.mean(sf_full * sf_full, axis=0)
            p_c[:, b, w] = np.mean(sf_c * sf_c, axis=0)
            p_rest[:, b, w] = np.mean(sf_rest * sf_rest, axis=0)
            direct_cross[:, b, w] = 2.0 * np.mean(sf_c * sf_rest, axis=0)

    cross = p_full - p_c - p_rest
    parity_diff = np.abs(cross - direct_cross)
    parity_max_abs = float(np.max(parity_diff))
    if parity_max_abs >= BAND_PARITY_ABS_LIMIT:
        raise AssertionError(f"Band cross parity failed: max_abs={parity_max_abs:.3e}")

    denom = p_c + p_rest
    valid = denom >= power_floor
    cross_ratio = np.full(shape, np.nan, dtype=np.float64)
    cancellation_db = np.full(shape, np.nan, dtype=np.float64)
    if np.any(valid):
        cross_ratio[valid] = cross[valid] / denom[valid]
        cancellation_db[valid] = 10.0 * np.log10(
            np.maximum(p_full[valid] / denom[valid], ratio_floor)
        )

    return {
        "P_full": p_full,
        "P_C": p_c,
        "P_rest": p_rest,
        "cross": cross,
        "direct_cross": direct_cross,
        "cross_ratio": cross_ratio,
        "cancellation_dB": cancellation_db,
        "parity_max_abs": parity_max_abs,
        "delay": int(delay),
        "bands": bands,
        "windows": [list(w) for w in windows],
    }


def compare_arms(
    cand: dict,
    ref: dict,
    *,
    power_floor: float = POWER_FLOOR,
    ratio_floor: float = RATIO_FLOOR,
) -> dict:
    """Compute per-circuit narrowband deltas (cand vs ref), NaN where undefined."""
    p_cand = cand["P_full"]
    p_ref = ref["P_full"]
    if p_cand.shape != p_ref.shape:
        raise ValueError("Candidate and reference shapes do not match")

    shape = p_ref.shape
    full_delta_db = np.full(shape, np.nan, dtype=np.float64)
    valid_ref = p_ref >= power_floor
    if np.any(valid_ref):
        full_delta_db[valid_ref] = 10.0 * np.log10(
            np.maximum(p_cand[valid_ref] / p_ref[valid_ref], ratio_floor)
        )

    cr_cand = cand["cross_ratio"]
    cr_ref = ref["cross_ratio"]
    valid_cr = np.isfinite(cr_cand) & np.isfinite(cr_ref)
    cross_ratio_delta = np.full(shape, np.nan, dtype=np.float64)
    cross_ratio_delta[valid_cr] = cr_cand[valid_cr] - cr_ref[valid_cr]

    db_cand = cand["cancellation_dB"]
    db_ref = ref["cancellation_dB"]
    valid_db = np.isfinite(db_cand) & np.isfinite(db_ref)
    cancellation_db_delta = np.full(shape, np.nan, dtype=np.float64)
    cancellation_db_delta[valid_db] = db_cand[valid_db] - db_ref[valid_db]

    return {
        "full_delta_dB": full_delta_db,
        "cross_ratio_delta": cross_ratio_delta,
        "cancellation_dB_delta": cancellation_db_delta,
    }


def measure_source_activity(
    source_voice: np.ndarray,
    *,
    windows=None,
    bands=None,
    fs: int = SR,
    active_rel_threshold: float = 0.01,
    active_abs_floor: float = POWER_FLOOR,
) -> dict:
    """Derive fixed source-only energy arrays and 100ms activity mask from stereo source_voice."""
    src = np.asarray(source_voice, dtype=np.float64)
    if src.ndim != 2 or src.shape[1] != 2 or not np.isfinite(src).all():
        raise ValueError(f"Expected finite (N, 2) source_voice, got shape {src.shape}")
    if windows is None:
        windows = DEFAULT_WINDOWS
    if bands is None:
        bands = third_octave_bands()
    filters = make_bandpass_filters(bands, fs=fs)
    slices = _window_slices(len(src), windows, 0, fs)

    broadband_ms = np.array(
        [float(np.mean(np.sum(src[sl, :] ** 2, axis=1))) for sl in slices],
        dtype=np.float64,
    )
    band_ms = np.empty((len(bands), len(windows)), dtype=np.float64)
    for b, sos in enumerate(filters):
        filtered = sosfilt(sos, src, axis=0)
        for w, sl in enumerate(slices):
            band_ms[b, w] = float(np.mean(np.sum(filtered[sl, :] ** 2, axis=1)))

    if len(broadband_ms) > 1:
        env = broadband_ms[1:]
        thresh = max(float(np.max(env)) * active_rel_threshold, active_abs_floor)
        active_100ms = env > thresh
    else:
        active_100ms = np.zeros((0,), dtype=bool)

    return {
        "broadband_ms": broadband_ms,
        "band_ms": band_ms,
        "active_100ms": active_100ms,
    }


def json_float(value):
    """Convert float/scalar to JSON-safe float or None (no NaN/Inf)."""
    if value is None:
        return None
    val = float(value)
    return val if np.isfinite(val) else None


def _source_active_flag(window_idx: int, active_100ms: np.ndarray):
    if window_idx == 0:
        return None
    idx = window_idx - 1
    if 0 <= idx < len(active_100ms):
        return bool(active_100ms[idx])
    return None


def _rank_arm_rows(
    track: str,
    arm: str,
    measured: dict,
    circuits_meta: list,
    bands: list,
    windows: list,
    active_100ms: np.ndarray,
    *,
    window_indices,
    limit: int = 50,
):
    cr = measured["cross_ratio"]
    rows = []
    for c in range(cr.shape[0]):
        label = circuits_meta[c]["label"]
        for b in range(cr.shape[1]):
            fc = bands[b][0]
            for w in window_indices:
                val = cr[c, b, w]
                if not np.isfinite(val):
                    continue
                rows.append((
                    float(val),
                    {
                        "track": track,
                        "arm": arm,
                        "circuit_id": int(c),
                        "circuit_label": label,
                        "band_index": int(b),
                        "center_hz": round(float(fc), 3),
                        "window_index": int(w),
                        "window_seconds": windows[w],
                        "source_active": _source_active_flag(w, active_100ms),
                        "P_full": json_float(measured["P_full"][c, b, w]),
                        "P_C": json_float(measured["P_C"][c, b, w]),
                        "P_rest": json_float(measured["P_rest"][c, b, w]),
                        "cross": json_float(measured["cross"][c, b, w]),
                        "direct_cross": json_float(measured["direct_cross"][c, b, w]),
                        "cross_ratio": json_float(val),
                        "cancellation_dB": json_float(measured["cancellation_dB"][c, b, w]),
                    },
                ))
    rows.sort(key=lambda item: item[0])
    return [row for _, row in rows[:limit]]


def _rank_comparison_rows(
    track: str,
    comp_name: str,
    comp: dict,
    cand: dict,
    ref: dict,
    circuits_meta: list,
    bands: list,
    windows: list,
    active_100ms: np.ndarray,
    *,
    metric: str,
    by_abs: bool,
    window_indices,
    limit: int = 50,
):
    arr = comp[metric]
    rows = []
    for c in range(arr.shape[0]):
        label = circuits_meta[c]["label"]
        for b in range(arr.shape[1]):
            fc = bands[b][0]
            for w in window_indices:
                val = arr[c, b, w]
                if not np.isfinite(val):
                    continue
                score = -abs(float(val)) if by_abs else float(val)
                rows.append((
                    score,
                    {
                        "track": track,
                        "comparison": comp_name,
                        "circuit_id": int(c),
                        "circuit_label": label,
                        "band_index": int(b),
                        "center_hz": round(float(fc), 3),
                        "window_index": int(w),
                        "window_seconds": windows[w],
                        "source_active": _source_active_flag(w, active_100ms),
                        "full_delta_dB": json_float(comp["full_delta_dB"][c, b, w]),
                        "cross_ratio_delta": json_float(comp["cross_ratio_delta"][c, b, w]),
                        "cancellation_dB_delta": json_float(comp["cancellation_dB_delta"][c, b, w]),
                        "cand_P_full": json_float(cand["P_full"][c, b, w]),
                        "ref_P_full": json_float(ref["P_full"][c, b, w]),
                        "cand_cross_ratio": json_float(cand["cross_ratio"][c, b, w]),
                        "ref_cross_ratio": json_float(ref["cross_ratio"][c, b, w]),
                        "cand_cancellation_dB": json_float(cand["cancellation_dB"][c, b, w]),
                        "ref_cancellation_dB": json_float(ref["cancellation_dB"][c, b, w]),
                    },
                ))
    rows.sort(key=lambda item: item[0])
    return [row for _, row in rows[:limit]]


def _file_sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run_probe(directory: Path, out: Path, *, windows=None, bands=None):
    """Run the bounded narrowband intra-vocal C/rest diagnostic into fresh --out."""
    directory = Path(directory)
    out = Path(out)
    out.mkdir(parents=True, exist_ok=False)

    manifest_path = directory / "manifest.json"
    manifest = json.loads(manifest_path.read_text())
    if windows is None:
        windows = DEFAULT_WINDOWS
    if bands is None:
        bands = third_octave_bands()

    chain = AmpChain()
    assert_default_linear_chain(chain)
    delay = int(chain.total_a_delay[0])

    circuits_meta = [
        {
            "circuit_id": i,
            "label": chain.label[i],
            "out_src": int(chain.out_src[i]),
            "total_a_delay_samples": int(chain.total_a_delay[i]),
        }
        for i in range(16)
    ]

    tensors = {
        "tracks": np.asarray(manifest["tracks"]),
        "band_centers_hz": np.asarray([fc for fc, _, _ in bands], dtype=np.float64),
        "band_edges_hz": np.asarray([[lo, hi] for _, lo, hi in bands], dtype=np.float64),
        "windows_seconds": np.asarray(windows, dtype=np.float64),
        "circuit_ids": np.arange(16, dtype=np.int32),
    }

    tracks_summary = []
    all_arm_rows_4s = []
    all_arm_rows_active = []
    all_comp_rows = {}
    all_arms_seen = set()
    all_comps_seen = set()

    for track in manifest["tracks"]:
        z = np.load(directory / f"{track}.npz")
        arms = ("N0", "N1", "R") if "R_voice" in z.files else ("N0", "N1")
        if "models" in manifest and ("R" in manifest["models"]) != ("R" in arms):
            raise ValueError(f"Track {track}: manifest models {manifest['models']} vs NPZ arms {arms}")
        all_arms_seen.update(arms)

        src_act = measure_source_activity(z["source_voice"], windows=windows, bands=bands, fs=SR)
        tensors[f"{track}__source_voice_broadband_ms"] = src_act["broadband_ms"]
        tensors[f"{track}__source_voice_band_ms"] = src_act["band_ms"]
        tensors[f"{track}__source_active_100ms"] = src_act["active_100ms"]

        active_win_indices = [1 + int(i) for i in np.flatnonzero(src_act["active_100ms"])]
        arm_results = {}
        closure_meta = {}

        for arm in arms:
            y_full, y_c, y_rest, closure = decompose_with_chain(chain, z[f"{arm}_voice"])
            measured = measure_decomposition(
                y_full,
                y_c,
                y_rest,
                delay=delay,
                windows=windows,
                bands=bands,
                fs=SR,
            )
            arm_results[arm] = measured
            closure_meta[arm] = {
                **closure,
                "band_cross_parity_max_abs": measured["parity_max_abs"],
            }
            for key in (
                "P_full",
                "P_C",
                "P_rest",
                "cross",
                "direct_cross",
                "cross_ratio",
                "cancellation_dB",
            ):
                tensors[f"{track}__{arm}__{key}"] = measured[key]

            all_arm_rows_4s.extend(
                _rank_arm_rows(
                    track,
                    arm,
                    measured,
                    circuits_meta,
                    bands,
                    windows,
                    src_act["active_100ms"],
                    window_indices=[0],
                    limit=100,
                )
            )
            if active_win_indices:
                all_arm_rows_active.extend(
                    _rank_arm_rows(
                        track,
                        arm,
                        measured,
                        circuits_meta,
                        bands,
                        windows,
                        src_act["active_100ms"],
                        window_indices=active_win_indices,
                        limit=100,
                    )
                )

        comp_pairs = [("N1_vs_N0", "N1", "N0")]
        if "R" in arms:
            comp_pairs.extend([("N0_vs_R", "N0", "R"), ("N1_vs_R", "N1", "R")])

        for comp_name, cand_arm, ref_arm in comp_pairs:
            all_comps_seen.add(comp_name)
            comp = compare_arms(arm_results[cand_arm], arm_results[ref_arm])
            for key in ("full_delta_dB", "cross_ratio_delta", "cancellation_dB_delta"):
                tensors[f"{track}__{comp_name}__{key}"] = comp[key]

            bucket = all_comp_rows.setdefault(
                comp_name,
                {
                    "neg_full_4s": [],
                    "abs_full_4s": [],
                    "neg_cross_ratio_4s": [],
                    "neg_full_active": [],
                    "abs_full_active": [],
                    "neg_cross_ratio_active": [],
                },
            )
            bucket["neg_full_4s"].extend(
                _rank_comparison_rows(
                    track,
                    comp_name,
                    comp,
                    arm_results[cand_arm],
                    arm_results[ref_arm],
                    circuits_meta,
                    bands,
                    windows,
                    src_act["active_100ms"],
                    metric="full_delta_dB",
                    by_abs=False,
                    window_indices=[0],
                    limit=100,
                )
            )
            bucket["abs_full_4s"].extend(
                _rank_comparison_rows(
                    track,
                    comp_name,
                    comp,
                    arm_results[cand_arm],
                    arm_results[ref_arm],
                    circuits_meta,
                    bands,
                    windows,
                    src_act["active_100ms"],
                    metric="full_delta_dB",
                    by_abs=True,
                    window_indices=[0],
                    limit=100,
                )
            )
            bucket["neg_cross_ratio_4s"].extend(
                _rank_comparison_rows(
                    track,
                    comp_name,
                    comp,
                    arm_results[cand_arm],
                    arm_results[ref_arm],
                    circuits_meta,
                    bands,
                    windows,
                    src_act["active_100ms"],
                    metric="cross_ratio_delta",
                    by_abs=False,
                    window_indices=[0],
                    limit=100,
                )
            )
            if active_win_indices:
                bucket["neg_full_active"].extend(
                    _rank_comparison_rows(
                        track,
                        comp_name,
                        comp,
                        arm_results[cand_arm],
                        arm_results[ref_arm],
                        circuits_meta,
                        bands,
                        windows,
                        src_act["active_100ms"],
                        metric="full_delta_dB",
                        by_abs=False,
                        window_indices=active_win_indices,
                        limit=100,
                    )
                )
                bucket["abs_full_active"].extend(
                    _rank_comparison_rows(
                        track,
                        comp_name,
                        comp,
                        arm_results[cand_arm],
                        arm_results[ref_arm],
                        circuits_meta,
                        bands,
                        windows,
                        src_act["active_100ms"],
                        metric="full_delta_dB",
                        by_abs=True,
                        window_indices=active_win_indices,
                        limit=100,
                    )
                )
                bucket["neg_cross_ratio_active"].extend(
                    _rank_comparison_rows(
                        track,
                        comp_name,
                        comp,
                        arm_results[cand_arm],
                        arm_results[ref_arm],
                        circuits_meta,
                        bands,
                        windows,
                        src_act["active_100ms"],
                        metric="cross_ratio_delta",
                        by_abs=False,
                        window_indices=active_win_indices,
                        limit=100,
                    )
                )

        tracks_summary.append({
            "track": track,
            "arms": list(arms),
            "comparisons": [name for name, _, _ in comp_pairs],
            "closure": closure_meta,
            "source_activity": {
                "active_100ms_count": int(np.sum(src_act["active_100ms"])),
                "active_100ms_indices": [int(i) for i in np.flatnonzero(src_act["active_100ms"])],
                "window0_broadband_ms": json_float(src_act["broadband_ms"][0]),
            },
        })

    tensors["arms"] = np.asarray(sorted(all_arms_seen))
    tensors["comparisons"] = np.asarray(sorted(all_comps_seen))
    np.savez_compressed(out / "tensors.npz", **tensors)

    all_arm_rows_4s.sort(key=lambda r: r["cross_ratio"])
    all_arm_rows_active.sort(key=lambda r: r["cross_ratio"])
    ranked_comparisons = {}
    for comp_name, bucket in all_comp_rows.items():
        bucket["neg_full_4s"].sort(key=lambda r: r["full_delta_dB"])
        bucket["abs_full_4s"].sort(key=lambda r: -abs(r["full_delta_dB"]))
        bucket["neg_cross_ratio_4s"].sort(key=lambda r: r["cross_ratio_delta"])
        bucket["neg_full_active"].sort(key=lambda r: r["full_delta_dB"])
        bucket["abs_full_active"].sort(key=lambda r: -abs(r["full_delta_dB"]))
        bucket["neg_cross_ratio_active"].sort(key=lambda r: r["cross_ratio_delta"])
        ranked_comparisons[comp_name] = {
            "largest_negative_full_delta_dB_4s": bucket["neg_full_4s"][:50],
            "largest_abs_full_delta_dB_4s": bucket["abs_full_4s"][:50],
            "largest_negative_cross_ratio_delta_4s": bucket["neg_cross_ratio_4s"][:50],
            "largest_negative_full_delta_dB_active_100ms": bucket["neg_full_active"][:50],
            "largest_abs_full_delta_dB_active_100ms": bucket["abs_full_active"][:50],
            "largest_negative_cross_ratio_delta_active_100ms": bucket["neg_cross_ratio_active"][:50],
        }

    here = Path(__file__).resolve().parent
    amp_chain_path = here.parent / "soundamp-virtual-cabin" / "amp_dsp_chain.py"
    source_hashes = {
        "centre_narrowband.py": _file_sha256(Path(__file__).resolve()),
        "speaker_attack_audit.py": _file_sha256(here / "speaker_attack_audit.py"),
        "amp_dsp_chain.py": _file_sha256(amp_chain_path),
        "probe_manifest.json": _file_sha256(manifest_path),
    }

    report = {
        "scope": __doc__,
        "diagnostic_notes": [
            "Electrical intra-circuit C-vs-rest interference diagnostics on supplied vocal 6-ch PCM through default linear conditional AmpChain.",
            "Not audibility, SPL, cabin IR, HRTF, timbre acceptance, or pass/fail thresholds.",
            "Powers are strictly per physical circuit (0..15) and are NEVER summed across circuits.",
            "Negative cross or negative cross_ratio alone does not prove pathological candidate change; inspect delta vs N0 and vs R.",
            "Silent/absent denominators (< power_floor) are reported as null (NaN in tensors.npz), never fake zero.",
            "power_floor (1e-12) and ratio_floor (1e-18) are strictly numerical reporting floors (guarding division/log10), never measured cancellation depth, audibility, or pass/fail thresholds.",
            "13 1/3-octave bands (200 * 2**(k/3) <= 4000, k=0..12): centers 200.0..3200.0 Hz, last band [2850.88, 3591.87] Hz; does NOT cover 4000 Hz.",
            "All 41 raw windows are preserved in tensors.npz; source_active_100ms is derived solely from fixed stereo source_voice.",
        ],
        "source_hashes": source_hashes,
        "probe_manifest": manifest,
        "model_metadata": chain.metadata(),
        "sample_rate": SR,
        "common_delay_samples": delay,
        "power_floor": POWER_FLOOR,
        "ratio_floor": RATIO_FLOOR,
        "windows_seconds": [list(w) for w in windows],
        "bands": [
            {"band_index": i, "center_hz": round(fc, 6), "lo_hz": round(lo, 6), "hi_hz": round(hi, 6)}
            for i, (fc, lo, hi) in enumerate(bands)
        ],
        "circuit_ids": list(range(16)),
        "circuits": circuits_meta,
        "tensors_file": "tensors.npz",
        "tracks": tracks_summary,
        "ranked_diagnostic_rows": {
            "arm_most_negative_cross_ratio_4s": all_arm_rows_4s[:50],
            "arm_most_negative_cross_ratio_active_100ms": all_arm_rows_active[:50],
            "comparisons": ranked_comparisons,
        },
    }

    (out / "report.json").write_text(json.dumps(report, indent=2, allow_nan=False) + "\n")
    (out / "DONE").write_text(
        "conditional narrowband electrical interference diagnostics complete, no acoustic/perceptual acceptance claim\n"
    )
    return report


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("directory", help="frame_probes output directory containing manifest.json and <track>.npz")
    p.add_argument("--out", required=True, help="Fresh output directory (must not exist)")
    a = p.parse_args()
    run_probe(Path(a.directory), Path(a.out))


if __name__ == "__main__":
    main()
