#!/usr/bin/env python3
"""Frozen native/coarse classifier tradeoff on cached, identically labelled cells.

Uses source-energy weighted POSTERIOR, not C PCM transfer or perceptual quality.
A deterministic song partition keeps offset fitting apart from its diagnostic
check. All these songs were already used for development; this is not a fresh
holdout or a blind final quality test. Extra windows reuse the same songs.
"""
import argparse
import hashlib
import json
from pathlib import Path

import numpy as np
import torch
from calib_frontier import Ruler, bounds, margins
from native_pair_report import finite


def windows(ruler, bias):
    t = ruler.torch
    with t.no_grad():
        p = t.sigmoid(ruler.z+float(bias))
        v = t.bincount(ruler.idx, weights=ruler.pv*p, minlength=ruler.n)/ruler.dv
        o = t.bincount(ruler.idx, weights=ruler.po*p, minlength=ruler.n)/ruler.do
    return t.stack([v, o], 1).cpu().numpy()


def song_values(values, rows, tracks):
    return {t: np.nanmean([values[i] for i, r in enumerate(rows) if r['track'] == t], axis=0)
            for t in tracks}


def mean_voice(ruler, rows, tracks, bias):
    return float(np.nanmean([v[0] for v in song_values(windows(ruler, bias), rows, tracks).values()]))


def paired(control, candidate, rows, tracks):
    c, n = song_values(control, rows, tracks), song_values(candidate, rows, tracks)
    delta = np.stack([n[t]-c[t] for t in tracks])
    rng = np.random.default_rng(7341)
    boot = np.nanmean(delta[rng.integers(len(delta), size=(10000, len(delta)))], axis=1)
    return dict(songs=len(tracks), control_mean=np.nanmean(list(c.values()), axis=0).tolist(),
                candidate_mean=np.nanmean(list(n.values()), axis=0).tolist(),
                delta_mean=np.nanmean(delta, axis=0).tolist(),
                exploratory_bootstrap95=np.nanpercentile(boot, [2.5, 97.5], axis=0).tolist(),
                per_song={t: dict(control=c[t].tolist(), candidate=n[t].tolist(),
                                  delta=(n[t]-c[t]).tolist()) for t in tracks})


def main(a):
    root, out = Path(a.directory), Path(a.out)
    out.mkdir(parents=True, exist_ok=False)
    rows = json.loads((root/'N0/evaluation_rows.json').read_text())
    nrows = json.loads((root/'N1/evaluation_rows.json').read_text())
    ident = lambda r: (r['track'], r['mode'], r['start'], r['genre'])
    assert [ident(r) for r in rows] == [ident(r) for r in nrows]
    rulers = {arm: {mode: Ruler(torch.load(root/arm/(mode+'_cells.pt'), map_location='cpu', weights_only=False))
                    for mode in ('dev', 'extra')} for arm in ('net_c', 'C26', 'N0', 'N1')}
    tracks = sorted({r['track'] for r in rows}, key=lambda t: hashlib.sha256(('native-s9:'+t).encode()).hexdigest())
    fitting, checking = tracks[:2*len(tracks)//3], tracks[2*len(tracks)//3:]
    devrows = [r for r in rows if r['mode'] == 'dev']
    target = mean_voice(rulers['N0']['dev'], devrows, fitting, 0)
    lo, hi = -12., 12.
    assert mean_voice(rulers['N1']['dev'], devrows, fitting, lo) < target < mean_voice(rulers['N1']['dev'], devrows, fitting, hi)
    for _ in range(35):
        mid = (lo+hi)/2
        if mean_voice(rulers['N1']['dev'], devrows, fitting, mid) < target:
            lo = mid
        else:
            hi = mid
    bias = (lo+hi)/2
    result = dict(scope=__doc__, coordinate_order=['voice posterior', 'instrument posterior'],
                  selection=dict(scale=1, bias_inside_scale=bias, fit_tracks=fitting, check_tracks=checking,
                                 target_mean_voice=target), matched={}, feasibility={})
    for mode in ('dev', 'extra'):
        rr = [r for r in rows if r['mode'] == mode]
        c, n = windows(rulers['N0'][mode], 0), windows(rulers['N1'][mode], bias)
        # Frozen probes follow the numbered dev rows; they do not enter fitting.
        assert len(c) >= len(rr)
        result['matched'][mode] = {label: paired(c[:len(rr)], n[:len(rr)], rr, ts)
                                  for label, ts in [('fit_songs', fitting), ('check_songs', checking), ('all', tracks)]}
    for arm in ('C26', 'N0', 'N1'):
        ref = rulers['net_c']['dev'].at(1, 0)
        frontier = [bounds(rulers[arm]['dev'], ref, s) for s in np.linspace(.5, 8, 31)]
        best = max(frontier, key=lambda d: d['gap'])
        scale, bias = best['scale'], (best['lower']+best['upper'])/2
        result['feasibility'][arm] = dict(scale_grid=np.linspace(.5, 8, 31).tolist(), best=best,
            feasible=bool(best['gap'] >= 0), frontier=frontier,
            extra_diagnostic_margins=margins(rulers[arm]['extra'].at(scale, bias), rulers['net_c']['extra'].at(1, 0)))
    (out/'report.json').write_text(json.dumps(finite(result), indent=2, allow_nan=False)+'\n')
    print(json.dumps(finite(dict(selection=result['selection'], matched={m: {k: {x:v for x,v in d.items() if x != 'per_song'} for k,d in r.items()} for m,r in result['matched'].items()},
                                feasibility={k:v['best'] for k,v in result['feasibility'].items()})), indent=2, allow_nan=False))


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('directory')
    p.add_argument('--out', required=True)
    main(p.parse_args())
