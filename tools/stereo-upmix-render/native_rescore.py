#!/usr/bin/env python3
"""Re-evaluate fixed checkpoints with exact, tie-correct ROC and cached cells.

No training. Raw posterior and logit AUC are both reported. Speaker-event kinds
are not stem isolation; this program reports classifier evidence only.
"""
import argparse
import hashlib
import json
from pathlib import Path

import numpy as np
import native_vocal as nv
import vocal_checkpoint as vc
import mask_net as mn


def clean(x):
    if isinstance(x, dict):
        return {k: clean(v) for k, v in x.items()}
    if isinstance(x, (tuple, list)):
        return [clean(v) for v in x]
    if isinstance(x, (float, np.floating)) and not np.isfinite(x):
        return None
    return x


class TrunkHead:
    def __init__(self, torch, net, mapping):
        self.torch, self.net, self.mapping = torch, net, mapping

    def logits(self, features):
        f = mn.standardize(self.torch, features).clamp(-6, 6)
        _, _, logits = self.net.trunk(f)
        logits = logits[..., self.mapping, :]
        return logits[..., 0], logits


def native(a):
    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=False)
    records = {}
    for specification in a.models:
        label, path = specification.split('=', 1)
        import torch
        ck = torch.load(path, map_location='cpu', weights_only=False)
        manifest = ck.get('native_grid_manifest', {})
        is_native = bool(manifest.get('native', False))
        torch, net, head, roles, device = (nv.load(a.init, False, 8) if label == 'net_c'
                                                else vc.load(a.init, path, 8))
        if label == 'net_c':
            head = TrunkHead(torch, net, head.mapping)
        else:
            if manifest:
                assert manifest['init_sha256'] == hashlib.sha256(Path(a.init).read_bytes()).hexdigest()
        net.modules.eval()
        calls = []

        def measure(torch, head, stems, roles):
            with torch.no_grad():
                f, irm, w, P, ctr = nv.targets(torch, stems)
                z, trunk = head.logits(f)
                probability = torch.sigmoid(z)
                m = torch.sigmoid(trunk)
                m[..., roles.vocals] = probability
                mn.LAST['ctr'] = ctr
                values = mn.mask_space_metrics(torch, m, irm, w, P, roles)
                valid = (w > .15) & ctr
                pos = (irm[..., roles.vocals] > .6) & valid
                neg = (irm[..., roles.names.index('other')] > .6) & valid
                auc, ties = mn.score_auc(torch, probability[pos], probability[neg], with_ties=True)
                log_auc, log_ties = mn.score_auc(torch, z[pos], z[neg], with_ties=True)
                values.update(auc_voc_ctr=auc, probability_tie_fraction=ties,
                              logit_auc_voc_ctr=log_auc, logit_tie_fraction=log_ties)
                pv = P[..., roles.vocals]*(irm[..., roles.vocals] > .5)*ctr
                po = sum(P[..., g]*(irm[..., g] > .6) for g in roles.eligible)*ctr
                keep = (pv > 0) | (po > 0)
                calls.append((z[keep].detach().cpu(), pv[keep].detach().cpu(), po[keep].detach().cpu()))
                values.update(vocal_owned_centred_energy=float(pv.sum()), other_owned_centred_energy=float(po.sum()),
                              auc_voice_cells=int(pos.sum()), auc_other_cells=int(neg.sum()))
                keys = ('auc_voc_ctr', 'voc_on_voc_ctr', 'voc_on_other_ctr', 'probability_tie_fraction',
                        'logit_auc_voc_ctr', 'logit_tie_fraction', 'vocal_owned_centred_energy',
                        'other_owned_centred_energy', 'auc_voice_cells', 'auc_other_cells')
                return {k: values[k] for k in keys if k in values}

        nv.measure = measure
        evaluation, rows = nv.evaluate(a, torch, net, head, roles, device)
        target = out/label
        target.mkdir()
        (target/'evaluation.json').write_text(json.dumps(clean(evaluation), indent=2, allow_nan=False)+'\n')
        (target/'evaluation_rows.json').write_text(json.dumps(clean(rows), indent=2, allow_nan=False)+'\n')
        for mode in ('dev', 'extra'):
            cached = [(row['genre'], *calls[i]) for i, row in enumerate(rows) if row['mode'] == mode]
            if mode == 'dev':
                tail = calls[len(rows):]
                frozen_sizes = [1 if a.smoke else len(xs) for xs in torch.load(a.rock_dev, map_location='cpu', weights_only=False)]
                offset = 0
                for group, count in enumerate(frozen_sizes):
                    cached.extend(('frozen:'+str(group), *values) for values in tail[offset:offset+count])
                    offset += count
                assert offset == len(tail)
            torch.save(cached, target/(mode+'_cells.pt'))
        records[label] = dict(checkpoint=path, sha256=hashlib.sha256(Path(path).read_bytes()).hexdigest(),
                              all={mode: clean(evaluation[mode]['ALL']) for mode in ('dev', 'extra')})
        (out/'summary.json').write_text(json.dumps(records, indent=2, allow_nan=False)+'\n')
        print(label, json.dumps(records[label]['all'], allow_nan=False), flush=True)
        del calls, head, net
    (out/'DONE').write_text('exact tie-correct native-ruler rescore complete\n')


def memory(a):
    import oracle_memory as om
    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=False)
    reports = {}
    for specification in a.models:
        label, path = specification.split('=', 1)
        import torch
        ck = torch.load(path, map_location='cpu', weights_only=False)
        original = a.init
        a.init, a.seed = path, 7
        torch, net, head, roles, device = om.load(a, label == 'oracle')
        head.proj.load_state_dict(ck['oracle_memory'])
        net.modules.eval()
        report = om.eval_arm(a, torch, net, head, roles, device, label)
        a.init = original
        reports[label] = report
        (out/(label+'.json')).write_text(json.dumps(clean(report), indent=2, allow_nan=False)+'\n')
        del head, net
    (out/'summary.json').write_text(json.dumps(clean(reports), indent=2, allow_nan=False)+'\n')
    (out/'DONE').write_text('exact tie-correct old-ruler memory rescore complete\n')


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('mode', choices=('native', 'memory'))
    p.add_argument('--init', required=True)
    p.add_argument('--models', nargs='+', required=True)
    p.add_argument('--cache', required=True)
    p.add_argument('--genres', required=True)
    p.add_argument('--rock-dev', required=True)
    p.add_argument('--out', required=True)
    p.add_argument('--smoke', action='store_true')
    a = p.parse_args()
    (native if a.mode == 'native' else memory)(a)
