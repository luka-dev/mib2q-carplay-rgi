#!/usr/bin/env python3
"""Compare source-selected PCM6 probes through conditional J525 electronics.

Process the full excerpt with AmpChain (including its filters and delays), then
measure windows relative to the input event plus one common electronic delay.
Circuit powers add electrically; they are not SPL or an acoustic sum at an ear.
The input excerpts keep identical gain and compensated upmix latency. Controls
are the shipped classifier in the current scene, not verified car recordings.
"""

import argparse
import hashlib
import json
from pathlib import Path
import re
import sys

import numpy as np
import soundfile as sf
from scipy.signal import butter, sosfilt

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "soundamp-virtual-cabin"))
from amp_dsp_chain import AmpChain  # noqa: E402

SR = 48000
WINDOWS = ((-50, -10), (0, 25), (25, 50), (50, 100), (100, 200), (300, 800))
# Circuit groups follow SPEAKER_REFERENCE.md. Excluded bands remain absent,
# rather than a misleading 0 dB result for a driver that cannot play that band.
BANDS = {
    "body_300_3000": (300, 3000, {"front": [0, 1], "centre": [10], "rear_doors": [8, 9], "effects": [6, 7]}),
    "presence_2000_6000": (2000, 6000, {"front": [0, 1], "centre": [10, 11], "rear_doors": [8, 9], "effects": [6, 7]}),
    "top_6000_16000": (6000, 16000, {"front": [0, 1], "centre": [11], "rear_doors": [8, 9]}),
    "bass_40_80": (40, 80, {"front": [12, 13], "sub": [14, 15]}),
}


def energy_windows(samples, event, windows=WINDOWS):
    """Per-circuit mean squares; None for an incomplete source-relative window."""
    result = []
    for lo, hi in windows:
        start, stop = event + round(lo * SR / 1000), event + round(hi * SR / 1000)
        result.append(None if start < 0 or stop > len(samples) else np.mean(samples[start:stop] ** 2, axis=0))
    return result


def measure(chain, pcm, source_event):
    # Retain the inter-circuit delays. Align all circuits to front-mid circuit0,
    # not independently: doing the latter would erase electronic precedence.
    reference_delay = int(chain.total_a_delay[0])
    rendered = chain.process(pcm, capture_stages=False)["out"]
    result = {}
    for name, (lo, hi, groups) in BANDS.items():
        filtered = sosfilt(butter(2, (lo, hi), fs=SR, btype="bandpass", output="sos"), rendered, axis=0)
        rows = energy_windows(filtered, source_event + reference_delay)
        result[name] = {}
        for group, circuits in groups.items():
            result[name][group] = [None if row is None else float(row[circuits].sum()) for row in rows]
        if "centre" in groups:
            result[name]["front_zone"] = [None if row is None else float(row[groups["front"] + groups["centre"]].sum()) for row in rows]
        circuits = [i for ids in groups.values() for i in ids]
        result[name]["total_listed_circuits"] = [None if row is None else float(row[circuits].sum()) for row in rows]
    return result


def deltas(candidate, reference):
    result = {}
    for band, groups in reference.items():
        result[band] = {}
        for group, values in groups.items():
            result[band][group] = [None if x is None or y is None or y < 1e-12 else float(10 * np.log10(max(x, 1e-18) / y))
                                   for x, y in zip(candidate[band][group], values)]
    return result


def aggregate(rows):
    result = {}
    for kind in ("voice", "instrument"):
        selected = [r for r in rows if r["kind"] == kind]
        result[kind] = {}
        for comparison in rows[0]["deltas"]:
            report = {}
            for band, groups in rows[0]["deltas"][comparison].items():
                report[band] = {}
                for group in groups:
                    columns = []
                    for window in range(len(WINDOWS)):
                        values = [r["deltas"][comparison][band][group][window] for r in selected]
                        values = [v for v in values if v is not None]
                        columns.append(None if not values else dict(n=len(values), p05=float(np.percentile(values, 5)), median=float(np.median(values)), p95=float(np.percentile(values, 95)), min=float(min(values)), max=float(max(values))))
                    report[band][group] = columns
            result[kind][comparison] = report
    return result


def self_test():
    # The event is delayed once for all channels. A later rear event remains
    # later, and incomplete windows cannot silently contribute clipped means.
    signal = np.zeros((4800, 2))
    signal[1000:2200, 0] = 1
    signal[1249:2449, 1] = 2
    measured = energy_windows(signal, 1000, ((0, 25), (25, 50), (-30, -20)))
    assert np.isclose(measured[0][0], 1)
    assert np.isclose(measured[0][1], 4 * (1200 - 249) / 1200)
    assert measured[2] is None
    assert deltas({"x": {"y": [1, None]}}, {"x": {"y": [1, None]}}) == {"x": {"y": [0.0, None]}}


def main(a):
    self_test()
    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=False)
    chain = AmpChain()
    records = []
    for path in sorted(Path(a.candidate_dir).glob("*_candidate_a10.wav")):
        match = re.fullmatch(r"([mr]\d+)_(voice|instrument)_(\d+)_candidate_a10", path.stem)
        if not match:
            raise ValueError(path)
        track, kind, frame = match.groups()
        prefix = f"{track}_{kind}_{frame}"
        # attack_audit uses centre=i*128+512, clipping to1s of prehistory.
        event = min(SR, int(frame) * 128 + 512)
        powers, fingerprints = {}, {}
        expected_shape = None
        for case, wav in {
            "net_c": Path(a.control_dir) / (prefix + "_net_c.wav"),
            "candidate_a30": Path(a.control_dir) / (prefix + "_candidate_a30.wav"),
            "candidate_a10": path,
        }.items():
            pcm, rate = sf.read(wav, dtype="float64", always_2d=True)
            if rate != SR or pcm.shape[1] != 6 or not np.isfinite(pcm).all():
                raise ValueError(wav)
            if expected_shape is not None and pcm.shape != expected_shape:
                raise ValueError("paired excerpts have different lengths")
            expected_shape = pcm.shape
            powers[case] = measure(chain, pcm, event)
            fingerprints[case] = dict(path=str(wav), sha256=hashlib.sha256(wav.read_bytes()).hexdigest())
        records.append(dict(track=track, kind=kind, source_frame=int(frame), source_event_offset_samples=event,
                            source_precontext_ms=event / 48, files=fingerprints, circuit_power=powers,
                            deltas={"a10_vs_a30": deltas(powers["candidate_a10"], powers["candidate_a30"]),
                                    "a30_vs_net_c": deltas(powers["candidate_a30"], powers["net_c"])}))
        print(prefix, flush=True)
        (out / "rows.json").write_text(json.dumps(records, indent=2) + "\n")
    if not records:
        raise ValueError("no paired probes")
    metadata = dict(model=chain.metadata(), common_electronic_alignment_samples=int(chain.total_a_delay[0]),
                    windows_ms=WINDOWS, bands={k: dict(hz=v[:2], groups=v[2]) for k, v in BANDS.items()},
                    scope="conditional electrical circuit drive; no cabin acoustics/live-state/SPL or listening verdict",
                    units="sum of per-circuit full-scale-normalised mean squares; not watts or acoustic power",
                    band_coverage="some bands partially overlap driver ranges; no invented rectangular acoustic response or sensitivity",
                    source_selection="same first vocal onset and strongest input instrumental attack as attack_audit; output-independent",
                    comparison="shipped classifier/current scene vs C26; not verified installed-car binary")
    (out / "summary.json").write_text(json.dumps(dict(metadata=metadata, probes=len(records), summary=aggregate(records)), indent=2) + "\n")
    (out / "DONE").write_text("conditional speaker audit complete\n")


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--control-dir", required=True)
    p.add_argument("--candidate-dir", required=True)
    p.add_argument("--out", required=True)
    main(p.parse_args())
