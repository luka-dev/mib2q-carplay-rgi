#!/usr/bin/env python3
"""genre_eval.py — the goal's numbers for a vocal row: the frozen synthetic windows, then every MUSDB genre.

  genre_eval.py --cache CACHE --genres musdb_tracklist.csv --rock-dev rockdev6.pt [--bias B ...] shipped.pt new.pt

Frozen windows (train()'s --rock-dev file; centred cells 200-4000 Hz): the vocal posterior on a guitar wall and
on a mix of unrelated parts with nobody singing, on the voice when someone is, and the AUC voice vs other.
Genres (dev split, three 6 s windows per song: the loudest-vocal one and two fixed others): the same row on
real songs.  --bias adds B to a conv2048g net's vocal logit (its MLP's last bias): the operating point is free
after training, the ranking (AUC) is not.  The rear columns are net c's and are not this net's to move: a
conv2048g net supplies the vocal row only (hook/audio/scene_voc.h).
"""
import argparse, csv, os, sys
import numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mask_net as mn

COLS = ("voc_on_voc_ctr", "voc_on_other_ctr", "auc_voc_ctr")
YT_GENRES = ("rap", "reggae", "electronic", "rnb_soul_funk", "jazz", "classical", "latin", "country_folk", "kpop_jpop", "metal_punk",
             "rock_alt", "pop", "world", "blues")
MERGE = "vocals=lead_vocal+other_vocal;drum_core=drum_core+cymbals+percussion;bass=bass;other=other"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cache", required=True); ap.add_argument("--genres", required=True); ap.add_argument("--rock-dev")
    ap.add_argument("--bias", type=float, action="append"); ap.add_argument("models", nargs="+")
    ap.add_argument("--lag", type=int, default=0, help="score every row against the stems N controls later: the row reaches the engine late")
    ap.add_argument("--held", action="store_true", help="score every control with the row held between runs (what the car hears), not the runs alone")
    a = ap.parse_args()
    key = lambda t: "".join(c if c.isalnum() else "_" for c in t)
    genre = {"musdb_" + key(r["Track Name"]): r["Genre"] for r in csv.DictReader(open(a.genres, encoding="utf-8"))}
    dev = [t for t in mn.load_split(a.cache)["dev"] if t in genre]
    for t in mn.load_split(a.cache)["dev"]:              # teacher-labelled songs of the other genres (teacher_cache.py): yt_<genre>_<song>
        if t.startswith("yt_"):
            g0 = next(g for g in sorted(YT_GENRES, key=len, reverse=True) if t.startswith("yt_" + g + "_"))
            genre[t] = "yt:" + g0; dev.append(t)
    n = int(6 * mn.SR)
    for model in a.models:
        torch, net, roles, d = mn.load_model(model)
        ck = torch.load(model, map_location="cpu")
        mn.CTL_STRIDE = int(ck.get("ctl_stride", 1))
        mn.EVAL_LAG = a.lag - int(ck.get("decide_late", 0))      # a decide-late net is scored where its answer points
        if a.held:                                   # every net on the car's ruler: all controls, rows held between runs
            mn.HELD_STRIDE, mn.CTL_STRIDE = mn.CTL_STRIDE, 1
        _, merge_idx = mn.parse_merge(MERGE)
        g = ck.get("arch") in ("conv2048g", "conv2048s")
        vlast = [k for k in ck["state"] if k.endswith(".2.bias")][-1] if g else None   # the vocal MLP's last bias, whatever its index
        for bias in (a.bias or [0.0]) if g else [0.0]:
            if g:
                net.voc[2].bias.data.fill_(float(ck["state"][vlast]) + bias)
            print(f"== {model}" + (f"  bias {bias:+.2f}, runs every {mn.CTL_STRIDE} controls" if g else ""))
            if a.rock_dev:
                sets = [x.to(d) for x in torch.load(a.rock_dev)]
                m = [mn.evaluate_x(torch, net, x, roles) for x in sets]
                print(f"  frozen windows: wall {m[0].get('voc_on_other_ctr', float('nan')):.3f}  mix {m[2].get('voc_on_other_ctr', float('nan')):.3f}   "
                      f"voice on wall {m[1].get('voc_on_voc_ctr', float('nan')):.3f} (other {m[1].get('voc_on_other_ctr', float('nan')):.3f}, AUC {m[1].get('auc_voc_ctr', float('nan')):.3f})   "
                      f"voice in mix {m[3].get('voc_on_voc_ctr', float('nan')):.3f} (other {m[3].get('voc_on_other_ctr', float('nan')):.3f}, AUC {m[3].get('auc_voc_ctr', float('nan')):.3f})")
            acc = {}
            with torch.no_grad():
                for t in dev:
                    path = os.path.join(a.cache, t + ".npy"); N = mn.npy_header(path)[0][2]
                    for s in (mn.dev_excerpt(path, n), N // 4, N // 2):
                        x = torch.as_tensor(mn.merge_groups(mn.expand_slots(mn.read_window(path, int(s), n)), merge_idx)[None], device=d) / 32768
                        one = {}
                        mn._eval_one(torch, net, x, np.random.default_rng(0), roles, one)
                        for gg in (genre[t], "ALL"):
                            for k in COLS + (() if g else ("other_own_to_rear", "vocal_own_to_rear")):
                                if k in one:
                                    acc.setdefault(gg, {}).setdefault(k, []).append(one[k][0])
            cols = COLS + (() if g else ("other_own_to_rear", "vocal_own_to_rear"))
            print(f"  {'genre':20s} songs  " + "  ".join(f"{c[:16]:>16s}" for c in cols) + ("   (rear = net c's, unchanged)" if g else ""))
            for gg in sorted(acc, key=lambda q: (q == "ALL", q)):
                print(f"  {gg:20s} {sum(genre[t] == gg for t in dev) if gg != 'ALL' else len(dev):5d}  " +
                      "  ".join(f"{np.nanmedian(acc[gg].get(c, [np.nan])):16.3f}" for c in cols))


if __name__ == "__main__":
    main()
