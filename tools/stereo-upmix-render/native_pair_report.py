#!/usr/bin/env python3
"""Strict-JSON paired native-grid report, including frozen probes and uncertainty.

Bootstrap unit is a held-out song, not its correlated excerpts. The interval is
exploratory on this selection set; it is not a universal quality/listening test.
Raw experiment files remain untouched, including their undefined NaN AUCs.
"""
import argparse
import json
from pathlib import Path

import numpy as np


def finite(value):
    if isinstance(value, dict):
        return {k: finite(v) for k, v in value.items()}
    if isinstance(value, (list, tuple)):
        return [finite(v) for v in value]
    if isinstance(value, (float, np.floating)) and not np.isfinite(value):
        return None
    return value


def aggregate_rows(control, native, mode, key, genre=None):
    paired = {}
    for c, n in zip(control, native):
        if c['mode'] != mode or (genre is not None and c['genre'] != genre):
            continue
        cv, nv = c['metrics'].get(key), n['metrics'].get(key)
        if cv is not None and nv is not None and np.isfinite([cv, nv]).all():
            paired.setdefault(c['track'], []).append(nv-cv)
    per_song = {track: float(np.mean(values)) for track, values in paired.items()}
    if not per_song:
        return dict(songs=0, mean_paired_delta=None, bootstrap_95=None)
    values = np.array(list(per_song.values()))
    if len(values) < 5:
        return dict(songs=len(values), mean_paired_delta=float(values.mean()),
                    bootstrap_95=None, small_group=True, per_song_delta=per_song)
    rng = np.random.default_rng(4817)
    bootstrap = values[rng.integers(len(values), size=(10000, len(values)))].mean(1)
    return dict(songs=len(values), mean_paired_delta=float(values.mean()),
                bootstrap_95=np.percentile(bootstrap, (2.5, 97.5)).tolist(),
                per_song_delta=per_song)


def report(directory):
    directory = Path(directory)
    manifests = [json.loads((directory/arm/'manifest.json').read_text()) for arm in ('N0_s8', 'N1_s8')]
    for key in ('source_sha256', 'init_sha256', 'batch_fingerprints', 'seed', 'steps', 'batch', 'grid'):
        assert manifests[0][key] == manifests[1][key], key
    assert manifests[0]['native'] is False and manifests[1]['native'] is True
    rows = [json.loads((directory/arm/'evaluation_rows.json').read_text()) for arm in ('N0_s8', 'N1_s8')]
    identity = lambda r: (r['track'], r['genre'], r['mode'], r['start'])
    assert [identity(r) for r in rows[0]] == [identity(r) for r in rows[1]]
    evaluations = [json.loads((directory/arm/'evaluation.json').read_text()) for arm in ('N0_s8', 'N1_s8')]
    result = dict(scope=__doc__, paired_fingerprints=len(manifests[0]['batch_fingerprints']),
                  evaluated_windows=len(rows[0]), undefined_values='null; not zero', modes={}, frozen={})
    metrics = ('auc_voc_ctr', 'voc_on_voc_ctr', 'voc_on_other_ctr')
    genres = sorted({r['genre'] for r in rows[0]})
    for mode in ('dev', 'extra'):
        result['modes'][mode] = dict(control=finite(evaluations[0][mode]), native=finite(evaluations[1][mode]),
            paired={group: {key: aggregate_rows(*rows, mode, key, None if group == 'ALL' else group) for key in metrics}
                    for group in ['ALL']+genres})
    for i, name in enumerate(('wall', 'wall_with_voice', 'unrelated_vocal_p0', 'unrelated_vocal_p1')):
        c, n = evaluations[0]['frozen'][i], evaluations[1]['frozen'][i]
        result['frozen'][name] = dict(control=finite(c), native=finite(n),
            delta=finite({k: n[k]-c[k] for k in metrics if k in c and k in n}))
    (directory/'comparison.json').write_text(json.dumps(finite(result), indent=2, allow_nan=False)+'\n')
    print(json.dumps({mode: result['modes'][mode]['paired']['ALL'] for mode in ('dev', 'extra')}, indent=2), flush=True)
    return result


def self_test():
    c = [dict(track='a', genre='x', mode='dev', start=i, metrics={'v': 0.}) for i in range(3)]
    n = [{**r, 'metrics': {'v': .2}} for r in c]
    c.append(dict(track='b', genre='x', mode='dev', start=0, metrics={'v': 0.}))
    n.append({**c[-1], 'metrics': {'v': -.2}})
    measured = aggregate_rows(c, n, 'dev', 'v')
    assert measured['songs'] == 2 and abs(measured['mean_paired_delta']) < 1e-12
    assert finite({'undefined': float('nan')}) == {'undefined': None}


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('directory', type=Path)
    args = parser.parse_args()
    self_test()
    report(args.directory)
