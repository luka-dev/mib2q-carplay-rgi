#!/usr/bin/env python3
"""Pilot cache for mask_net.py train from the pilot dataset (2026-11-15), same layout as
`mask_net.py cache`: <name>.npy [7,2,n] int16 at 48 kHz + <name>.json + split.json.

  pilot_cache.py --root /mnt/shared/datasets/upmix-audio --out <cache dir>

MUSDB18-HQ: vocals/drums/bass/other -> slots lead_vocal/drum_core/bass/other; its own test
half is the dev split.  Guitar-only sets (GuitarSet pickup mixes, EGDB) are joined into
10-minute "songs" that hold only the `other` slot: mixes with no voice at all.
ponytail: no artist-disjoint split and no cross-song stem mixing; add when the pilot says the data helps.
"""
import argparse, json, os, sys
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path
import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from mask_net import GROUPS, SR

SLOT = {"vocals": 0, "drums": 2, "bass": 5, "other": 6}


def load48(p):
    import soundfile as sf
    from scipy.signal import resample_poly
    from math import gcd
    x, sr = sf.read(p, dtype="float32", always_2d=True)
    x = (np.repeat(x, 2, 1) if x.shape[1] == 1 else x[:, :2]).T
    if sr != SR:
        g = gcd(SR, sr)
        x = resample_poly(x, SR // g, sr // g, axis=1).astype(np.float32)
    return x


def save(out, stack, meta):
    peak = np.abs(stack.sum(0)).max() + 1e-9
    stack *= 0.7 / peak                                  # the harness level, as mask_net.py cache
    np.save(out, (np.clip(stack, -1, 1) * 32767).astype(np.int16))
    json.dump(meta, open(str(out)[:-4] + ".json", "w"))


def musdb_one(job):
    d, out = job
    parts = {k: load48(d / (k + ".wav")) for k in SLOT}
    n = min(v.shape[1] for v in parts.values())
    stack = np.zeros((len(GROUPS), 2, n), np.float32)
    for k, v in parts.items():
        stack[SLOT[k]] = v[:, :n]
    artist, _, song = d.name.partition(" - ")
    save(out, stack, {"present": [i in SLOT.values() for i in range(len(GROUPS))], "artist": artist, "song": song, "source": "musdb18hq"})
    return f"{d.name}: {n / SR:.0f} s"


def guitar_one(job):
    """Files joined end to end into one slot: 6 = a voice-less instrument, 0 = a voice alone."""
    files, out, src, slot = job
    x = np.concatenate([load48(f) for f in files], 1)
    stack = np.zeros((len(GROUPS), 2, x.shape[1]), np.float32)
    stack[slot] = x
    save(out, stack, {"present": [i == slot for i in range(len(GROUPS))], "artist": src, "song": Path(out).stem, "source": src})
    return f"{Path(out).stem}: {x.shape[1] / SR:.0f} s"


NIN_VOC, NIN_DRUM, NIN_BASS = ("lv", "bv", "voc"), ("drums", "perc", "tamb"), ("bass",)


def nin_one(job):
    """NIN "The Slip" multitracks: the whole song by stem name, and its guitars alone (real distorted stereo
    guitars with no voice: the hard negatives of the vocal row)."""
    d, out, out_g = job
    stems = sorted(d.rglob("*.flac"))
    parts = [(f.stem.split()[-1].lower(), load48(f)) for f in stems]
    n = min(v.shape[1] for _, v in parts)
    stack, gtr = np.zeros((len(GROUPS), 2, n), np.float32), np.zeros((len(GROUPS), 2, n), np.float32)
    for name, v in parts:
        slot = 0 if name in NIN_VOC else 2 if name in NIN_DRUM else 5 if name in NIN_BASS else 6
        stack[slot] += v[:, :n]
        if "gtr" in name or "riff" in name:
            gtr[6] += v[:, :n]
    save(out, stack, {"present": [bool(np.abs(g).max() > 0) for g in stack], "artist": "Nine Inch Nails", "song": d.name, "source": "nin_the_slip"})
    if np.abs(gtr).max() > 0:
        save(out_g, gtr, {"present": [i == 6 for i in range(len(GROUPS))], "artist": "Nine Inch Nails", "song": d.name + " guitars", "source": "nin_the_slip"})
    return f"{d.name}: {n / SR:.0f} s, {len(parts)} stems"


def slakh_one(job):
    try:                                      # the archive was cut short once: a damaged or half-unpacked track is left out
        return _slakh_one(job)
    except Exception as e:
        return f"{job[0].name}: SKIPPED ({type(e).__name__}: {e})"


def _slakh_one(job):
    """Slakh2100: MIDI pieces played by samplers, one stem per instrument.  Drums and bass by the metadata,
    every other instrument is "other"; there is no voice."""
    import re
    d, out = job
    meta = (d / "metadata.yaml").read_text()
    parts = {}
    for sid, body in re.findall(r"^  (S\d+):\n((?:    .*\n)+)", meta, re.M):
        f = d / "stems" / (sid + ".flac")
        if f.exists():
            cls = re.search(r"inst_class: (.*)", body).group(1).strip()
            parts[f] = 2 if re.search(r"is_drum: true", body) else 5 if cls == "Bass" else 6
    try:
        xs = {f: load48(f) for f in parts}
    except Exception as e:                    # the archive was cut short once: a damaged track is left out, not fatal
        return f"{d.name}: SKIPPED ({e})"
    if not xs:
        return f"{d.name}: SKIPPED (no stems)"
    n = min(v.shape[1] for v in xs.values())
    stack = np.zeros((len(GROUPS), 2, n), np.float32)
    for f, slot in parts.items():
        stack[slot] += xs[f][:, :n]
    save(out, stack, {"present": [bool(np.abs(g).max() > 0) for g in stack], "artist": "slakh", "song": d.name, "source": "slakh2100"})
    return f"{d.name}: {n / SR:.0f} s, {len(parts)} stems"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", required=True); ap.add_argument("--out", required=True); ap.add_argument("--jobs", type=int, default=8)
    ap.add_argument("--slakh", type=int, default=0, help="take this many Slakh tracks (stems/slakh, in name order)")
    a = ap.parse_args()
    root, out = Path(a.root), Path(a.out)
    out.mkdir(parents=True, exist_ok=True)
    split, mjobs, gjobs, njobs = {}, [], [], []
    nin = sorted(p for p in root.glob("stems/nin_the_slip/*") if p.is_dir())
    for i, d in enumerate(nin):
        t, tg = "nin_" + d.name, "ningtr_" + d.name
        split[t] = split[tg] = "dev" if i >= len(nin) - 2 else "train"
        if not (out / (t + ".npy")).exists():
            njobs.append((d, out / (t + ".npy"), out / (tg + ".npy")))
    for half, name in (("train", "train"), ("test", "dev")):
        for d in sorted(p for p in root.glob(f"stems/musdb18hq/**/{half}/*") if (p / "vocals.wav").exists()):
            t = "musdb_" + "".join(c if c.isalnum() else "_" for c in d.name)
            split[t] = name
            if not (out / (t + ".npy")).exists():
                mjobs.append((d, out / (t + ".npy")))
    sjobs = []
    for i, d in enumerate(sorted(p.parent for p in root.glob("stems/slakh/**/mix.flac"))[:a.slakh]):
        t = "slakh_" + d.name
        split[t] = "dev" if i % 10 == 9 else "train"
        if not (out / (t + ".npy")).exists():
            sjobs.append((d, out / (t + ".npy")))
    for src, pat, slot in (("guitarset", "stems/guitarset/**/*_mix.wav", 6), ("egdb", "stems/egdb_bias_fx2/**/*.wav", 6),
                           ("vocalset", "stems/vocalset/FULL/**/*.wav", 0)):
        files, group, dur = sorted(root.glob(pat)), [], 0.0
        import soundfile as sf
        chunks = []
        for f in files:
            group.append(f); dur += sf.info(f).duration
            if dur >= 600:
                chunks.append(group); group, dur = [], 0.0
        if group:
            chunks.append(group)
        for i, g in enumerate(chunks):
            t = f"{src}_{i:03d}"
            split[t] = "dev" if i % 8 == 7 else "train"
            if not (out / (t + ".npy")).exists():
                gjobs.append((g, out / (t + ".npy"), src, slot))
    json.dump({"split": split, "groups": GROUPS, "sr": SR}, open(out / "split.json", "w"), indent=1)
    print(f"{len(split)} songs ({sum(v == 'train' for v in split.values())} train / {sum(v == 'dev' for v in split.values())} dev), "
          f"{len(mjobs)} musdb + {len(gjobs)} single-slot + {len(njobs)} nin + {len(sjobs)} slakh to cache", flush=True)
    with ProcessPoolExecutor(a.jobs) as ex:
        for fn, jobs in ((musdb_one, mjobs), (guitar_one, gjobs), (nin_one, njobs), (slakh_one, sjobs)):
            for i, r in enumerate(ex.map(fn, jobs)):
                print(f"  [{i + 1}/{len(jobs)}] {r}", flush=True)


if __name__ == "__main__":
    main()
