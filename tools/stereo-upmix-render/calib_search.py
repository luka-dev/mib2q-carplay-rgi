#!/usr/bin/env python3
"""calib_search.py — is there ONE read-out of a vocal net that is no worse than net c in every genre?

  calib_search.py --cache CACHE --genres musdb_tracklist.csv --rock-dev rockdev6.pt shipped.pt vocal.pt

The trained logit z is read as sigmoid(a * (z + b)): b moves the operating point, a > 1 is the "colder" read-out
(a voice gets more certain, an instrument less).  Both are monotone per cell, so the ranking (AUC) cannot
change, and both fold into the blob's weights (vocnet_blob.py to-bin: bias, scale).  For every (a, b) on a grid:
the frozen-window numbers of goal A.1 and the genres where the vocal posterior on voice is lower, or on
centred other cells higher, than net c's.
"""
import argparse, csv, os, sys
import numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mask_net as mn
from genre_eval import MERGE, YT_GENRES


def cells(torch, net, roles, x, stats, stride, held=False, late=0, lag=0):
    """One window -> (z vocal logit, voice-owned power, other-owned power) on the centred cells, flat."""
    mn.FEAT_STATS.update(stats); mn.CTL_STRIDE = 1 if held else stride
    f, irm, wt, P = mn.targets_and_features(torch, x, np.random.default_rng(0), augment=False, fine=mn.net_is_fine(net))
    logits = (mn.hold_rows(torch, net._logits(f[:, stride - 1::stride]), stride, f.shape[1])
              if held and stride > 1 else net._logits(f))
    z = logits[..., roles.vocals]
    c = mn.LAST["ctr"].float()
    shift = lag - late
    if shift > 0:
        z, irm, P, c = z[:, :-shift], irm[:, shift:], P[:, shift:], c[:, shift:]
    elif shift < 0:
        k = -shift
        z, irm, P, c = z[:, k:], irm[:, :-k], P[:, :-k], c[:, :-k]
    Pv = P[..., roles.vocals] * (irm[..., roles.vocals] > 0.5).float() * c
    Po = sum(P[..., g] * (irm[..., g] > 0.6).float() for g in roles.eligible) * c
    return z.flatten(), Pv.flatten(), Po.flatten()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cache", required=True); ap.add_argument("--genres", required=True); ap.add_argument("--rock-dev", required=True)
    ap.add_argument("shipped"); ap.add_argument("vocal")
    ap.add_argument("--held", action="store_true", help="score every control, holding rows between runs (same ruler as genre_eval --held)")
    ap.add_argument("--lag", type=int, default=0, help="additional row delivery lag in controls, after compensating the checkpoint's decide-late")
    a = ap.parse_args()
    key = lambda t: "".join(c if c.isalnum() else "_" for c in t)
    genre = {"musdb_" + key(r["Track Name"]): r["Genre"] for r in csv.DictReader(open(a.genres, encoding="utf-8"))}
    dev = [t for t in mn.load_split(a.cache)["dev"] if t in genre]
    for t in mn.load_split(a.cache)["dev"]:
        if t.startswith("yt_"):
            genre[t] = "yt:" + next(g for g in sorted(YT_GENRES, key=len, reverse=True) if t.startswith("yt_" + g + "_")); dev.append(t)
    n = int(6 * mn.SR)
    data = {}
    for tag, path in (("c", a.shipped), ("v", a.vocal)):
        torch, net, roles, d = mn.load_model(path)
        ck = torch.load(path, map_location="cpu"); stats, stride = dict(ck["feat_stats"]), int(ck.get("ctl_stride", 1))
        late = int(ck.get("decide_late", 0))
        print(f"{tag}: held={a.held} stride={stride} decide-late={late} lag={a.lag}", flush=True)
        _, merge_idx = mn.parse_merge(MERGE)
        rows = []
        with torch.no_grad():
            for t in dev:
                p = os.path.join(a.cache, t + ".npy"); N = mn.npy_header(p)[0][2]
                for s in (mn.dev_excerpt(p, n), N // 4, N // 2):
                    x = torch.as_tensor(mn.merge_groups(mn.expand_slots(mn.read_window(p, int(s), n)), merge_idx)[None], device=d) / 32768
                    rows.append((genre[t],) + tuple(v.cpu() for v in cells(torch, net, roles, x, stats, stride, a.held, late, a.lag)))
            froz = [[tuple(v.cpu() for v in cells(torch, net, roles, xs[i:i + 1].to(d), stats, stride, a.held, late, a.lag)) for i in range(xs.shape[0])] for xs in torch.load(a.rock_dev)]
        data[tag] = (rows, froz)

    def table(rows, sa, sb):
        acc = {}
        for g, z, Pv, Po in rows:
            m = torch.sigmoid(sa * (z + sb))
            if float(Pv.sum()) > 0: acc.setdefault(g, [[], []])[0].append(float((Pv * m).sum() / Pv.sum()))
            if float(Po.sum()) > 0: acc.setdefault(g, [[], []])[1].append(float((Po * m).sum() / Po.sum()))
        return {g: (np.median(v[0]) if v[0] else np.nan, np.median(v[1]) if v[1] else np.nan) for g, v in acc.items()}

    def frozen(froz, sa, sb):
        out = []
        for k, col in ((0, 2), (1, 1), (2, 2), (3, 1)):          # wall: other; wall+voice: voice; mix: other; mix+voice: voice
            vals = []
            for z, Pv, Po in froz[k]:
                P = Po if col == 2 else Pv
                if float(P.sum()) > 0: vals.append(float((P * torch.sigmoid(sa * (z + sb))).sum() / P.sum()))
            out.append(np.median(vals))
        return out                                               # wall, voice on wall, mix, voice in mix

    ref = table(data["c"][0], 1.0, 0.0)
    print("net c:", {g: tuple(round(float(x), 3) for x in v) for g, v in sorted(ref.items())})
    best = None
    for sa in (1.0, 1.25, 1.5, 2.0, 2.5, 3.0, 4.0):
        for sb in (0.0, -0.25, -0.5, -0.75, -1.0, -1.25, -1.5):
            tb = table(data["v"][0], sa, sb); fw = frozen(data["v"][1], sa, sb)
            bad = [f"{g}:{'voice' if tb[g][0] < ref[g][0] else ''}{'/' if tb[g][0] < ref[g][0] and tb[g][1] > ref[g][1] else ''}{'other' if tb[g][1] > ref[g][1] else ''}"
                   for g in sorted(ref) if tb[g][0] < ref[g][0] or tb[g][1] > ref[g][1]]
            a1 = fw[0] <= 0.20 and fw[2] <= 0.20 and fw[1] >= 0.60 and fw[3] >= 0.60
            print(f"a {sa:4.2f} b {sb:+5.2f}  A.1 {'ok ' if a1 else 'NO '} wall {fw[0]:.3f} mix {fw[2]:.3f} voice {fw[1]:.3f}/{fw[3]:.3f}  worse in {len(bad):2d} genres: {' '.join(bad)[:150]}", flush=True)
            if a1 and (best is None or len(bad) < best[0]): best = (len(bad), sa, sb)
    print("best with A.1:", best)


if __name__ == "__main__":
    main()
