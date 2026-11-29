#!/usr/bin/env python3
"""Paired native-three-lane transfer-loss pilot; never a production export.

Only loss differs between arms. Source allocation is an engineering surrogate,
not a perceptual metric. Gate, centre trim, rears, amp and cabin are excluded.
Run test_transfer.py before training. C compiler (CC, cc, clang or gcc) required.
"""
import argparse
import atexit
from concurrent.futures import ThreadPoolExecutor
import ctypes
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

import numpy as np
import torch
from torch.autograd.function import once_differentiable
import mask_net as mn
import native_vocal as nv

PARAMS = dict(attack_ms=30., release_ms=300., stats_ms=43., instrument_weight=1.,
              bce_anchor=.05, denominator_floor=1e-12, centre_fraction=1.,
              psi_limits=[.6, .9], low_hz=[150., 250.], high_hz=[4000., 6000.],
              initial_posterior=0., stats_initial='first frame',
              voice='sum((q(a)-q(w))^2*|Mv|^2)/sum(q(a)^2*|Mv|^2)',
              other='sum(q(w)*|Mo|^2)/sum(q(a)*|Mo|^2)', q='2*w*(2-w)',
              reduction='per-example then batch mean; denominators clamped',
              omitted=['gate', 'centre trim', 'rears', 'amp', 'cabin', 'OLA cross-frame terms'])
_LIB = None
_BUILD = None


def library():
    """Compile once per process in a temporary directory, never in source tree."""
    global _LIB, _BUILD
    if _LIB is None:
        compiler = os.environ.get('CC') or next((shutil.which(c) for c in ('cc', 'clang', 'gcc') if shutil.which(c)), None)
        if not compiler:
            raise RuntimeError('C compiler required; set CC to the compiler executable path')
        _BUILD = tempfile.TemporaryDirectory(prefix='transfer-ema-')
        dest = Path(_BUILD.name)/('ema.dll' if sys.platform == 'win32' else 'ema.so')
        subprocess.run([compiler, '-O3', '-std=c99', '-ffp-contract=off', '-shared',
                        *([] if sys.platform == 'win32' else ['-fPIC']),
                        str(Path(__file__).with_name('transfer_ema.c')), '-lm', '-o', str(dest)], check=True)
        lib = ctypes.CDLL(str(dest))
        lib.transfer_alpha.argtypes = [ctypes.c_float]
        lib.transfer_alpha.restype = ctypes.c_float
        for dtype, name, scalar in [(np.float32, 'f32', ctypes.c_float), (np.float64, 'f64', ctypes.c_double)]:
            array = np.ctypeslib.ndpointer(dtype=dtype, ndim=3, flags='C_CONTIGUOUS')
            dims = [ctypes.c_size_t]*4
            getattr(lib, 'forward_'+name).argtypes = [array]*3 + dims + [scalar, scalar, ctypes.c_int]
            getattr(lib, 'backward_'+name).argtypes = [array]*4 + dims
            getattr(lib, 'forward_'+name).restype = None
            getattr(lib, 'backward_'+name).restype = None
        # Windows cannot remove a loaded DLL. Register after TemporaryDirectory
        # so this runs before its weakref cleanup, after all worker threads exit.
        build_dir = _BUILD
        def cleanup():
            if sys.platform == 'win32':
                import _ctypes
                _ctypes.FreeLibrary(lib._handle)
            build_dir.cleanup()
        atexit.register(cleanup)
        _LIB = lib
    return _LIB


class _EMA(torch.autograd.Function):
    @staticmethod
    def forward(ctx, x, attack, release, repeat, seed_first):
        if x.ndim != 3 or min(x.shape) < 1 or x.dtype not in (torch.float32, torch.float64):
            raise ValueError('EMA needs nonempty [B,T,K] float32/float64 input')
        if repeat not in (1, 2):
            raise ValueError('EMA repeat must be 1 or 2')
        # Only contiguous CPU tensors become NumPy arrays / C pointers.
        cpu = x.detach().to('cpu').contiguous()
        B, T, K = x.shape
        y = np.empty((B, T*repeat, K), dtype=cpu.numpy().dtype)
        coeff = np.empty_like(y)
        suffix = 'f32' if x.dtype == torch.float32 else 'f64'
        getattr(library(), 'forward_'+suffix)(cpu.numpy(), y, coeff, B, T, K, repeat, attack, release, seed_first)
        ctx.save_for_backward(torch.from_numpy(coeff))
        ctx.shape, ctx.repeat, ctx.suffix, ctx.device = x.shape, repeat, suffix, x.device
        return torch.from_numpy(y).to(x.device)

    @staticmethod
    @once_differentiable
    def backward(ctx, grad):
        coeff, = ctx.saved_tensors
        dy = grad.detach().to('cpu').contiguous().numpy()
        B, T, K = ctx.shape
        dx, carry = np.zeros((B, T, K), dy.dtype), np.zeros((B, 1, K), dy.dtype)
        getattr(library(), 'backward_'+ctx.suffix)(dy, coeff.numpy(), dx, carry, B, T, K, ctx.repeat)
        return torch.from_numpy(dx).to(ctx.device), None, None, None, None


def ema(x, attack_ms=30., release_ms=300., repeat=2, seed_first=False):
    lib = library()
    return _EMA.apply(x, lib.transfer_alpha(attack_ms), lib.transfer_alpha(release_ms), repeat, seed_first)


def smoothstep(x, lo, hi):
    t = ((x-lo)/(hi-lo)).clamp(0, 1)
    return t*t*(3-2*t)


def spectrum(x):
    """Same sine/window/padding as nv.targets; returns [...,hop,513]."""
    shape = x.shape
    win = torch.sin(torch.pi*(torch.arange(1024, device=x.device)+.5)/1024)
    z = torch.stft(torch.nn.functional.pad(x.reshape(-1, shape[-1]), (256, 0)),
                   1024, 256, 1024, win, center=False, return_complex=True)
    return z.reshape(*shape[:-1], 513, -1).transpose(-1, -2)


def authority(X):
    """Mixture [B,2,H,129] -> 43 ms smoothed authority [B,H,129]."""
    L, R = X[:, 0], X[:, 1]
    stats = torch.cat((L.abs().square(), R.abs().square(), (L*R.conj()).real), -1)
    pl, pr, cross = ema(stats, 43., 43., repeat=1, seed_first=True).chunk(3, -1)
    psi = 2*cross/(pl+pr+1e-12)
    hz = torch.arange(X.shape[-1], device=X.device, dtype=pl.dtype)*(48000/1024)
    return smoothstep(psi, .6, .9)*smoothstep(hz, 150., 250.)*(1-smoothstep(hz, 4000., 6000.))


@torch.no_grad()
def source_targets(stems, vocal, controls):
    # O is the sum of other SIGNALS, preserving their cancellations/cross terms.
    v = stems[:, vocal]
    o = stems[:, [i for i in range(stems.shape[1]) if i != vocal]].sum(1)
    V, O = spectrum(v)[:, :, :2*controls, :129], spectrum(o)[:, :, :2*controls, :129]
    if V.shape[-2] != 2*controls:
        raise ValueError('Unsupported final target window')
    return authority(V+O), (V.mean(1)).abs().square(), (O.mean(1)).abs().square()


def allocation_loss(logits, target):
    a, pv, po = target
    w = a*ema(logits.sigmoid())
    qmax, q = 2*a*(2-a), 2*w*(2-w)
    dims = (1, 2)
    voice = (((qmax-q).square()*pv).sum(dims)/
             (qmax.square()*pv).sum(dims).clamp_min(PARAMS['denominator_floor'])).mean()
    other = ((q*po).sum(dims)/(qmax*po).sum(dims).clamp_min(PARAMS['denominator_floor'])).mean()
    return voice + PARAMS['instrument_weight']*other, voice, other


def objective(loss, logits, native, target, vocal):
    _, irm, weight, _, ctr = native
    anchor = nv.objective(torch, logits, irm, weight, ctr, vocal)
    if loss == 'control':
        return anchor
    if loss != 'transfer':
        raise ValueError(loss)
    return allocation_loss(logits, target)[0] + PARAMS['bce_anchor']*anchor


def sha(path):
    digest = hashlib.sha256()
    with open(path, 'rb') as f:
        for block in iter(lambda: f.read(1024*1024), b''):
            digest.update(block)
    return digest.hexdigest()


def json_hash(value):
    return hashlib.sha256(json.dumps(value, sort_keys=True, separators=(',', ':')).encode()).hexdigest()


def train(a):
    # A clearly paired runner mirroring nv.train: no monkeypatching/global hooks.
    library()
    _, net, head, roles, device = nv.load(a.init, True, a.seed)
    _, merge = mn.parse_merge(nv.MERGE)
    tracks = [t for t in mn.load_split(a.cache)['train'] if mn.npy_header(os.path.join(a.cache, t+'.npy'))[0][2] > 6*mn.SR]
    real = [t for t in tracks if t.startswith(('musdb_', 'nin_', 'slakh_', 'yt_'))]
    if not tracks or not real or not any(t.startswith(mn.ROCK_GTR) for t in tracks) or not any(t.startswith(('musdb_', 'nin_', 'vocalset_')) for t in tracks):
        raise ValueError('Required train/real/guitar/vocal pool is empty')

    def batch(index):
        rng = np.random.default_rng(np.random.SeedSequence([a.seed, index]))
        x = mn.batch_windows(torch, a.cache, real, 6., a.batch//2, rng, 'cpu', merge)
        y = mn.rock_windows(torch, a.cache, tracks, 6., a.batch-a.batch//2, rng, 'cpu', merge, unrelated_p=.5)
        return torch.cat([x, y])

    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=False)
    source = torch.load(a.init, map_location='cpu', weights_only=False)
    paths = [Path(__file__), Path(__file__).with_name('transfer_ema.c'), Path(nv.__file__), Path(mn.__file__),
             Path(__file__).with_name('genre_eval.py')]
    sources = {p.name: sha(p) for p in paths}
    # Header/size inventory is explicitly NOT a full audio content hash.
    inventory = [[t, list(mn.npy_header(Path(a.cache)/(t+'.npy'))[0]),
                  str(mn.npy_header(Path(a.cache)/(t+'.npy'))[1]),
                  (Path(a.cache)/(t+'.npy')).stat().st_size] for t in tracks]
    manifest = dict(native=True, seed=a.seed, steps=a.steps, batch=a.batch, lr=a.lr, loss=a.loss,
                    loss_params=PARAMS if a.loss == 'transfer' else {'objective': 'native_vocal.objective unchanged'},
                    source_sha256=sources['transfer_vocal.py'], source_hashes=sources,
                    loss_source_sha256=sources['transfer_vocal.py'] if a.loss == 'transfer' else sources['native_vocal.py'],
                    init_sha256=sha(a.init), cache_split_sha256=sha(Path(a.cache)/'split.json'),
                    cache_inventory_sha256=json_hash(inventory), cache_inventory_kind='train names/shapes/dtypes/bytes, NOT audio hash',
                    train_tracks_sha256=json_hash(tracks), real_tracks_sha256=json_hash(real),
                    grid='1024 sine / hop256 / two hops/control, centres256,512+512r',
                    head='half-even three-lane exact initial mapping', trainable='all vocal branch; trunk frozen',
                    loader_seed='numpy SeedSequence([seed, zero-based job index])', gain_seed=a.seed+4129,
                    batch_fingerprints=[], torch_version=torch.__version__, device=str(device),
                    alphas={str(ms): library().transfer_alpha(ms) for ms in (30., 300., 43.)},
                    evaluation='skipped' if a.skip_eval else 'native_vocal.evaluate after training only')
    manifest['loss_params_sha256'] = json_hash(manifest['loss_params'])
    manifest['paired_config_sha256'] = json_hash({k: manifest[k] for k in
        ('native', 'seed', 'steps', 'batch', 'lr', 'init_sha256', 'cache_split_sha256',
         'cache_inventory_sha256', 'train_tracks_sha256', 'real_tracks_sha256', 'source_hashes')})
    (out/'manifest.json').write_text(json.dumps(manifest, indent=2)+'\n')
    opt = torch.optim.AdamW([p for p in net.parameters() if p.requires_grad], lr=a.lr, weight_decay=0)
    scheduler = torch.optim.lr_scheduler.CosineAnnealingLR(opt, a.steps)
    net.modules.train()
    if device == 'cuda':
        torch.cuda.synchronize()
        torch.cuda.reset_peak_memory_stats()
    start_time = time.perf_counter()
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
                native = nv.targets(torch, stems)
                target = source_targets(stems, roles.vocals, native[0].shape[1]) if a.loss == 'transfer' else None
            z, _ = head.logits(native[0])
            value = objective(a.loss, z, native, target, roles.vocals)
            if not torch.isfinite(value):
                raise FloatingPointError(f'nonfinite loss at step {step}')
            opt.zero_grad(set_to_none=True)
            value.backward()
            torch.nn.utils.clip_grad_norm_([p for p in net.parameters() if p.requires_grad], 2, error_if_nonfinite=True)
            opt.step()
            scheduler.step()
            if step % 1000 == 0 or step == a.steps:
                torch.save({**source, 'arch': 'native_vocal_grid_s8', 'state': net.modules.state_dict(),
                            'native_grid_manifest': manifest, 'transfer_manifest': manifest,
                            'step': step, 'opt': opt.state_dict(), 'scheduler': scheduler.state_dict()}, out/'last.pt')
                print('step', step, 'loss', float(value.detach()), 'seconds', round(time.perf_counter()-start_time), flush=True)
    if device == 'cuda':
        torch.cuda.synchronize()
    timing = dict(seconds=time.perf_counter()-start_time, steps=a.steps,
                  peak_cuda_bytes=torch.cuda.max_memory_allocated() if device == 'cuda' else None)
    (out/'timing.json').write_text(json.dumps(timing, indent=2)+'\n')
    if not a.skip_eval:
        reports, rows = nv.evaluate(a, torch, net, head, roles, device)
        (out/'evaluation.json').write_text(json.dumps(reports, indent=2)+'\n')
        (out/'evaluation_rows.json').write_text(json.dumps(rows, indent=2)+'\n')
    (out/'DONE').write_text('research training complete; evaluation '+manifest['evaluation']+'\n')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--loss', choices=('control', 'transfer'), required=True)
    for name in ('init', 'cache', 'out'):
        p.add_argument('--'+name, required=True)
    p.add_argument('--steps', type=int, default=8000)
    p.add_argument('--batch', type=int, default=8)
    p.add_argument('--seed', type=int, default=8)
    p.add_argument('--lr', type=float, default=2e-4)
    p.add_argument('--genres')
    p.add_argument('--rock-dev')
    p.add_argument('--skip-eval', action='store_true', help='benchmark/smoke only; never reads dev payloads')
    p.add_argument('--smoke', action='store_true', help='limit post-training evaluation as native_vocal does')
    a = p.parse_args()
    if a.steps < 1 or a.batch < 2 or a.lr <= 0:
        p.error('steps >= 1, batch >= 2, lr > 0 required')
    if not a.skip_eval and not (a.genres and a.rock_dev):
        p.error('--genres and --rock-dev required unless --skip-eval')
    train(a)


if __name__ == '__main__':
    main()
