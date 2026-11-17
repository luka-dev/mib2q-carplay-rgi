#!/usr/bin/env python3
"""Readout feasibility bounds and extra-window check; no model training.

For each positive scale, all voice constraints imply b>=lo and all instrument
constraints imply b<=hi. Search those monotone bounds rather than a coarse grid.
This is dev-set model selection, not a generalisation proof.
"""

import argparse, csv, hashlib, json, os, sys
from pathlib import Path
import numpy as np
import mask_net as mn
from calib_search import cells
from genre_eval import MERGE, YT_GENRES


def digest(p):
    return hashlib.sha256(Path(p).read_bytes()).hexdigest()


def collect(path, a, mode):
    import torch

    key = hashlib.sha256(
        json.dumps(
            [
                digest(path),
                digest(Path(mn.__file__)),
                digest(Path(a.cache) / "split.json"),
                digest(a.genres),
                mode,
                os.stat(a.rock_dev).st_size,
                os.stat(a.rock_dev).st_mtime_ns,
            ]
        ).encode()
    ).hexdigest()[:24]
    cached = Path(a.out) / ("cells_" + key + ".pt")
    if cached.exists():
        return torch.load(cached, map_location="cpu", weights_only=False)
    _, net, roles, dev = mn.load_model(path)
    ck = torch.load(path, map_location="cpu", weights_only=False)
    stats, stride, late = (
        dict(ck["feat_stats"]),
        int(ck.get("ctl_stride", 1)),
        int(ck.get("decide_late", 0)),
    )
    genre = {
        "musdb_" + "".join(c if c.isalnum() else "_" for c in r["Track Name"]): r[
            "Genre"
        ]
        for r in csv.DictReader(open(a.genres, encoding="utf-8"))
    }
    tracks = [t for t in mn.load_split(a.cache)["dev"] if t in genre]
    for t in mn.load_split(a.cache)["dev"]:
        if t.startswith("yt_"):
            genre[t] = "yt:" + next(
                g
                for g in sorted(YT_GENRES, key=len, reverse=True)
                if t.startswith("yt_" + g + "_")
            )
            tracks.append(t)
    _, merge = mn.parse_merge(MERGE)
    data = []

    def add(tag, x):
        z, pv, po = cells(torch, net, roles, x, stats, stride, True, late, 0)
        keep = (pv > 0) | (po > 0)
        data.append(
            (
                tag,
                z[keep].detach().cpu(),
                pv[keep].detach().cpu(),
                po[keep].detach().cpu(),
            )
        )

    with torch.no_grad():
        for t in tracks:
            p = os.path.join(a.cache, t + ".npy")
            N = mn.npy_header(p)[0][2]
            n = 6 * mn.SR
            starts = (
                (mn.dev_excerpt(p, n), N // 4, N // 2)
                if mode == "dev"
                else (N // 10, N // 3, 2 * N // 3)
            )
            for start in starts:
                x = (
                    torch.as_tensor(
                        mn.merge_groups(
                            mn.expand_slots(
                                mn.read_window(p, min(int(start), N - n), n)
                            ),
                            merge,
                        )[None],
                        device=dev,
                    )
                    / 32768
                )
                add(genre[t], x)
        if mode == "dev":
            for k, xs in enumerate(
                torch.load(a.rock_dev, map_location="cpu", weights_only=False)
            ):
                for i in range(xs.shape[0]):
                    add("frozen:" + str(k), xs[i : i + 1].to(dev))
    torch.save(data, cached)
    print(
        "cached",
        path,
        mode,
        len(data),
        "windows",
        sum(len(v[1]) for v in data),
        "audible labelled centred cells",
        flush=True,
    )
    return data


class Ruler:
    def __init__(self, data):
        import torch

        self.torch = torch
        self.device = "cuda" if torch.cuda.is_available() else "cpu"
        self.tags = [v[0] for v in data]
        self.n = len(data)
        self.z = torch.cat([v[1] for v in data]).to(self.device)
        self.pv = torch.cat([v[2] for v in data]).to(self.device, dtype=torch.float64)
        self.po = torch.cat([v[3] for v in data]).to(self.device, dtype=torch.float64)
        self.idx = torch.repeat_interleave(
            torch.arange(self.n), torch.tensor([len(v[1]) for v in data])
        ).to(self.device)
        self.dv = torch.bincount(self.idx, weights=self.pv, minlength=self.n)
        self.do = torch.bincount(self.idx, weights=self.po, minlength=self.n)
        self.groups = {
            g: np.array([i for i, t in enumerate(self.tags) if t == g])
            for g in sorted(set(self.tags))
        }

    def at(self, scale, bias):
        t = self.torch
        with t.no_grad():
            p = t.sigmoid(float(scale) * (self.z + float(bias)))
            v = t.bincount(self.idx, weights=self.pv * p, minlength=self.n) / self.dv
            o = t.bincount(self.idx, weights=self.po * p, minlength=self.n) / self.do
            vals = t.stack([v, o], 1).cpu().numpy()
        return {
            g: np.nanmedian(vals[idx], axis=0).tolist()
            for g, idx in self.groups.items()
        }


def margins(table, ref):
    voice = [
        (table[g][0] - ref[g][0], g + ":voice")
        for g in ref
        if not g.startswith("frozen:")
    ]
    other = [
        (ref[g][1] - table[g][1], g + ":other")
        for g in ref
        if not g.startswith("frozen:")
    ]
    if "frozen:0" in table:
        voice += [
            (table["frozen:1"][0] - 0.6, "A1:wall_voice"),
            (table["frozen:3"][0] - 0.6, "A1:mix_voice"),
        ]
        other += [
            (0.2 - table["frozen:0"][1], "A1:wall"),
            (0.2 - table["frozen:2"][1], "A1:mix"),
        ]
    return min(voice), min(other)


def bounds(ruler, ref, scale):
    lo, hi = -8.0, 8.0
    for _ in range(18):
        mid = (lo + hi) / 2
        if margins(ruler.at(scale, mid), ref)[0][0] >= 0:
            hi = mid
        else:
            lo = mid
    lower = hi
    lo, hi = -8.0, 8.0
    for _ in range(18):
        mid = (lo + hi) / 2
        if margins(ruler.at(scale, mid), ref)[1][0] >= 0:
            lo = mid
        else:
            hi = mid
    upper = lo
    return dict(
        scale=float(scale),
        lower=lower,
        upper=upper,
        gap=upper - lower,
        voice_limit=margins(ruler.at(scale, lower), ref)[0][1],
        other_limit=margins(ruler.at(scale, upper), ref)[1][1],
    )


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--cache", required=True)
    p.add_argument("--genres", required=True)
    p.add_argument("--rock-dev", required=True)
    p.add_argument("--out", required=True)
    p.add_argument("shipped")
    p.add_argument("models", nargs="+")
    a = p.parse_args()
    Path(a.out).mkdir(parents=True, exist_ok=True)
    ref = Ruler(collect(a.shipped, a, "dev")).at(1, 0)
    altref = Ruler(collect(a.shipped, a, "extra")).at(1, 0)
    result = {}
    for model in a.models:
        ruler = Ruler(collect(model, a, "dev"))
        old = ruler.at(2, -0.5)
        print("old point", model, margins(old, ref), flush=True)
        scales = sorted(
            set(np.geomspace(0.5, 8, 33).tolist() + [1, 1.25, 1.5, 2, 2.5, 3, 4])
        )
        rows = []
        for scale in scales:
            b = bounds(ruler, ref, scale)
            rows.append(b)
            print(model, b, flush=True)
        best = max(rows, key=lambda r: r["gap"])
        # Refine only the predeclared neighbourhood of the best coarse scale.
        i = next(i for i, v in enumerate(rows) if v is best)
        if 0 < i < len(rows) - 1:
            from scipy.optimize import minimize_scalar

            fit = minimize_scalar(
                lambda x: -bounds(ruler, ref, x)["gap"],
                bounds=(rows[i - 1]["scale"], rows[i + 1]["scale"]),
                method="bounded",
                options={"xatol": 0.002},
            )
            b = bounds(ruler, ref, float(fit.x))
            if b["gap"] > best["gap"]:
                best = b
        bias = (best["lower"] + best["upper"]) / 2
        chosen = ruler.at(best["scale"], bias)
        extra = Ruler(collect(model, a, "extra")).at(best["scale"], bias)
        result[model] = dict(
            bounds=rows,
            best=best,
            chosen_bias=bias,
            dev_margins=margins(chosen, ref),
            dev=chosen,
            extra_margins=margins(extra, altref),
            extra=extra,
        )
        print(
            "RESULT",
            model,
            json.dumps(
                {
                    k: v
                    for k, v in result[model].items()
                    if k not in ("bounds", "dev", "extra")
                }
            ),
            flush=True,
        )
        (Path(a.out) / "frontier.json").write_text(
            json.dumps(
                dict(reference=ref, extra_reference=altref, models=result), indent=2
            )
            + "\n"
        )


if __name__ == "__main__":
    main()
