#!/usr/bin/env python3
"""Paired coarse/native vocal-head experiment on one engine-aligned ruler.

The native head has three lanes per coarse cell: offsets -1/0/+1 on even
half-even cells; odd cells use only their central lane. Duplicated initial
weights preserve the old mapped logits, including the otherwise awkward k=3,
7,... bins. This is a research checkpoint, not an exported C model.

C framing/mailbox probe: build/upmix-ideas/finetune/native_timing_s8.c. Relative
to Python fine features centred on512+512r, native target windows are centred
on256+512r and512+512r: 1024-point sine, hop256, TWO hops/control. Future-reflected
feature rows at the right edge are excluded. Both arms use exactly this ruler.
"""

import argparse
from concurrent.futures import ThreadPoolExecutor
import csv
import hashlib
import json
import os
from pathlib import Path
import time

import numpy as np
import mask_net as mn
from genre_eval import MERGE, YT_GENRES


class GridHead:
    def __init__(self, torch, net, native):
        self.torch, self.net, self.native = torch, net, native
        self.mapping = torch.as_tensor(np.rint(np.arange(129)/2).astype('int64'), device=next(net.parameters()).device)
        self.lanes = torch.arange(129, device=self.mapping.device)-2*self.mapping+1
        self.outputs = {}
        if native:
            old = net.vhead
            assert net.modules[10] is old
            net.vhead = torch.nn.Linear(old.in_features, 3).to(self.mapping.device)
            net.modules[10] = net.vhead
            self.expand(old, net.vhead)
            old = net.voc[2]
            net.voc[2] = torch.nn.Linear(old.in_features, 3).to(self.mapping.device)
            self.expand(old, net.voc[2])
            net.vhead.register_forward_hook(self.capture_head)
            net.voc.register_forward_hook(self.capture_tail)

    def expand(self, old, new):
        with self.torch.no_grad():
            new.weight.copy_(old.weight.expand(3, -1))
            new.bias.copy_(old.bias.expand(3))

    def capture_head(self, module, inputs, output):
        self.outputs['head'] = output

    def capture_tail(self, module, inputs, output):
        self.outputs['tail'] = output

    def logits(self, f):
        torch, net = self.torch, self.net
        f = mn.standardize(torch, f).clamp(-6, 6)
        with torch.no_grad():
            x, tm, trunk = net.trunk(f)
        coarse = net.vocal_runs(f, x, tm)
        if self.native:
            z = (self.outputs.pop('head') + self.outputs.pop('tail'))[..., self.mapping, self.lanes]
        else:
            z = coarse[..., self.mapping]
        return z, trunk[..., self.mapping, :]


def load(init, native, seed):
    torch = mn._torch()
    torch.manual_seed(seed)
    _, net, roles, device = mn.load_model(init)
    assert isinstance(net, mn.ConvNetSplit) and net.tail_stride == 1 and net.late == 0
    head = GridHead(torch, net, native)
    for p in net.parameters():
        p.requires_grad_(True)
    for layer in list(net.modules)[:5]:
        for p in layer.parameters():
            p.requires_grad_(False)
    # Expanded heads consume a different number of random initialisation draws.
    # Reset AFTER construction so both arms get identical random stem gains.
    torch.manual_seed(seed+4129)
    return torch, net, head, roles, device


def targets(torch, stems):
    mix = stems.sum(1)
    fine = mn.stft_fine(torch, mix)
    features = mn.features(torch, fine[:, 0], fine[:, 1])[:, 1:]
    win = torch.sin(torch.pi*(torch.arange(1024, device=stems.device)+.5)/1024)

    def transform(x):
        shape = x.shape
        z = torch.stft(torch.nn.functional.pad(x.reshape(-1, shape[-1]), (256, 0)),
                       1024, 256, 1024, win, center=False, return_complex=True)
        return z.reshape(*shape[:-1], 513, -1).transpose(-1, -2)

    # [B,G,2,frames,513] -> power averaged over the two held engine frames.
    G = transform(stems)
    power = G.abs().square().sum(2).permute(0, 2, 3, 1)
    n = min(features.shape[1], power.shape[1]//2, (stems.shape[-1]-1024)//512)
    P = power[:, :2*n, :129].reshape(stems.shape[0], n, 2, 129, stems.shape[1]).mean(2)
    irm = P/(P.sum(-1, keepdim=True)+1e-9)
    weight = (torch.log10(P.sum(-1)+1e-9)+6).clamp(0, 6)/6
    X = transform(mix)[:, :, :2*n, :129]
    pl = X[:, 0].abs().square().reshape(stems.shape[0], n, 2, 129).sum(2)
    pr = X[:, 1].abs().square().reshape(stems.shape[0], n, 2, 129).sum(2)
    cross = (X[:, 0]*X[:, 1].conj()).reshape(stems.shape[0], n, 2, 129).sum(2)
    ctr = (cross.real/(torch.sqrt(pl*pr)+1e-9) > .75) & ((torch.log(pl+1e-7)-torch.log(pr+1e-7)).abs() < 1.38)
    ctr[..., :5] = False
    ctr[..., 86:] = False
    return features[:, :n], irm, weight, P, ctr


def objective(torch, logits, irm, weight, ctr, vocal):
    t = irm[..., vocal]
    valid = (weight > .15).float()
    bce = torch.nn.functional.binary_cross_entropy_with_logits(logits, t, reduction='none')
    pos = (t > .6).float()*valid
    neg = (t < .2).float()*valid*(1+ctr.float())
    ambiguous = ((t >= .2) & (t <= .6)).float()*valid
    return ((bce*pos).sum()/(pos.sum()+1) + (bce*neg).sum()/(neg.sum()+1)
            + .25*(bce*ambiguous).sum()/(ambiguous.sum()+1))


def measure(torch, head, stems, roles):
    with torch.no_grad():
        f, irm, w, P, ctr = targets(torch, stems)
        z, trunk = head.logits(f)
        m = torch.sigmoid(trunk)
        m[..., roles.vocals] = torch.sigmoid(z)
        mn.LAST['ctr'] = ctr
        metrics = mn.mask_space_metrics(torch, m, irm, w, P, roles)
        torch.manual_seed(93271)
        metrics['auc_voc_ctr'] = 1-mn.dev_auc_vo(torch, m[..., roles.vocals], irm, w*ctr.float(), roles)
        return {k: metrics[k] for k in ('auc_voc_ctr', 'voc_on_voc_ctr', 'voc_on_other_ctr') if k in metrics}


def evaluate(a, torch, net, head, roles, device):
    names = {'musdb_'+''.join(c if c.isalnum() else '_' for c in r['Track Name']): r['Genre']
             for r in csv.DictReader(open(a.genres, encoding='utf-8'))}
    tracks = []
    for t in mn.load_split(a.cache)['dev']:
        if t.startswith('yt_'):
            names[t] = 'yt:'+next(g for g in sorted(YT_GENRES, key=len, reverse=True) if t.startswith('yt_'+g+'_'))
        if t in names:
            tracks.append(t)
    if a.smoke:
        tracks = tracks[:2]
    _, merge = mn.parse_merge(MERGE)
    rows, reports = [], {}
    net.modules.eval()
    n = 6*mn.SR
    for mode in ('dev', 'extra'):
        groups = {}
        for t in tracks:
            path = os.path.join(a.cache, t+'.npy')
            N = mn.npy_header(path)[0][2]
            starts = (mn.dev_excerpt(path, n), N//4, N//2) if mode == 'dev' else (N//10, N//3, 2*N//3)
            for start in starts:
                start = min(int(start), N-n)
                stems = torch.as_tensor(mn.merge_groups(mn.expand_slots(mn.read_window(path, start, n)), merge)[None], device=device)/32768
                values = measure(torch, head, stems, roles)
                rows.append(dict(track=t, genre=names[t], mode=mode, start=start, metrics=values))
                for group in ('ALL', names[t]):
                    for key, value in values.items():
                        groups.setdefault(group, {}).setdefault(key, []).append(value)
        reports[mode] = {g: {k: float(np.nanmedian(v)) for k, v in values.items()} for g, values in groups.items()}
        print('eval', mode, json.dumps(reports[mode]['ALL']), flush=True)
    frozen = []
    for batch in torch.load(a.rock_dev, map_location='cpu', weights_only=False):
        samples = batch[:1] if a.smoke else batch
        values = [measure(torch, head, sample[None].to(device), roles) for sample in samples]
        frozen.append({k: float(np.nanmedian([v[k] for v in values if k in v])) for k in set().union(*values)})
    reports['frozen'] = frozen
    return reports, rows


def self_test(a):
    torch, _, coarse, roles, device = load(a.init, False, a.seed)
    # Save random gains separately from model construction, just as training.
    stems = torch.randn(1, len(roles.names), 2, 8192, device=device)*.03
    f, irm, w, P, ctr = targets(torch, stems)
    assert f.shape[1]*512+1024 <= stems.shape[-1]
    expected, _ = coarse.logits(f)
    _, _, native, _, _ = load(a.init, True, a.seed)
    got, _ = native.logits(f)
    error = float((expected-got).abs().max().detach())
    assert error < 1e-5, error
    # Two exact windows: an impulse at sample0 appears in centres256 and512
    # with the half-sine weights at indices256 and0 respectively.
    impulse = torch.zeros_like(stems)
    impulse[0, 0, :, 0] = 1
    _, _, _, impulse_power, _ = targets(torch, impulse)
    expected_dc = torch.sin(torch.pi*(torch.tensor([256., 0.], device=device)+.5)/1024).square().mean()*2
    assert torch.allclose(impulse_power[0, 0, 0, 0], expected_dc, rtol=1e-5, atol=1e-7)
    assert (native.lanes[[3, 7, 127]] == 0).all()
    value = objective(torch, got, irm, w, ctr, roles.vocals)
    value.backward()
    assert native.net.vhead.weight.grad is not None
    assert native.net.c1.weight.grad is None
    print(json.dumps(dict(initial_max_logit_error=error, controls=f.shape[1], bins=got.shape[-1],
                          impulse_window_test='PASS', backward='PASS', frozen_trunk='PASS')), flush=True)


def train(a):
    torch, net, head, roles, device = load(a.init, a.native, a.seed)
    _, merge = mn.parse_merge(MERGE)
    tracks = [t for t in mn.load_split(a.cache)['train'] if mn.npy_header(os.path.join(a.cache, t+'.npy'))[0][2] > 6*mn.SR]
    real = [t for t in tracks if t.startswith(('musdb_', 'nin_', 'slakh_', 'yt_'))]

    def batch(index):
        rng = np.random.default_rng(np.random.SeedSequence([a.seed, index]))
        x = mn.batch_windows(torch, a.cache, real, 6., a.batch//2, rng, 'cpu', merge)
        y = mn.rock_windows(torch, a.cache, tracks, 6., a.batch-a.batch//2, rng, 'cpu', merge, unrelated_p=.5)
        return torch.cat([x, y])

    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=False)
    source = torch.load(a.init, map_location='cpu', weights_only=False)
    manifest = dict(native=a.native, seed=a.seed, steps=a.steps, batch=a.batch,
                    source_sha256=hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
                    init_sha256=hashlib.sha256(Path(a.init).read_bytes()).hexdigest(),
                    grid='1024 sine / hop256 / two hops/control, centres256,512+512r',
                    head='half-even three-lane exact initial mapping' if a.native else 'coarse scalar, half-even mapping',
                    trainable='all vocal branch; trunk frozen', batch_fingerprints=[])
    opt = torch.optim.AdamW([p for p in net.parameters() if p.requires_grad], lr=a.lr, weight_decay=0)
    scheduler = torch.optim.lr_scheduler.CosineAnnealingLR(opt, a.steps)
    net.modules.train()
    start_time = time.time()
    with ThreadPoolExecutor(4) as executor:
        pending = [executor.submit(batch, i) for i in range(4)]
        for step in range(1, a.steps+1):
            future = pending.pop(0)
            pending.append(executor.submit(batch, step+3))
            stems = future.result().to(device)
            with torch.no_grad():
                stems *= 10**(torch.empty(stems.shape[0], stems.shape[1], 1, 1, device=device).uniform_(-6, 6)/20)
                if step <= 2 or step % 1000 == 0 or step == a.steps:
                    digest = hashlib.sha256(stems[..., ::512].contiguous().cpu().numpy().tobytes()).hexdigest()
                    manifest['batch_fingerprints'].append([step, digest])
                    (out/'manifest.json').write_text(json.dumps(manifest, indent=2)+'\n')
                f, irm, w, P, ctr = targets(torch, stems)
            z, _ = head.logits(f)
            value = objective(torch, z, irm, w, ctr, roles.vocals)
            opt.zero_grad(set_to_none=True)
            value.backward()
            torch.nn.utils.clip_grad_norm_([p for p in net.parameters() if p.requires_grad], 2)
            opt.step()
            scheduler.step()
            if step % 1000 == 0 or step == a.steps:
                torch.save({**source, 'arch': 'native_vocal_grid_s8' if a.native else source['arch'],
                            'state': net.modules.state_dict(), 'native_grid_manifest': manifest,
                            'step': step, 'opt': opt.state_dict()}, out/'last.pt')
                print('step', step, 'loss', float(value.detach()), 'seconds', round(time.time()-start_time), flush=True)
    reports, rows = evaluate(a, torch, net, head, roles, device)
    (out/'evaluation.json').write_text(json.dumps(reports, indent=2)+'\n')
    (out/'evaluation_rows.json').write_text(json.dumps(rows, indent=2)+'\n')
    (out/'DONE').write_text('native-grid research arm complete\n')


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('mode', choices=('self-test', 'train'))
    p.add_argument('--init', required=True)
    p.add_argument('--native', action='store_true')
    p.add_argument('--cache')
    p.add_argument('--genres')
    p.add_argument('--rock-dev')
    p.add_argument('--out')
    p.add_argument('--steps', type=int, default=8000)
    p.add_argument('--batch', type=int, default=8)
    p.add_argument('--lr', type=float, default=2e-4)
    p.add_argument('--seed', type=int, default=8)
    p.add_argument('--smoke', action='store_true')
    a = p.parse_args()
    if a.mode == 'self-test':
        os.environ.setdefault('OMP_NUM_THREADS', '2')
        os.environ.setdefault('MKL_NUM_THREADS', '2')
        self_test(a)
    else:
        train(a)
