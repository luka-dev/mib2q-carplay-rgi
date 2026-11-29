#!/usr/bin/env python3
"""Paired local-phase residual tap pilot on top of T4 native warm start.

Research checkpoint only (`arch='native_local_vocal_s11'`); never a production export.
Both `--tap off` and `--tap on` warm-start from the same T4 native checkpoint,
add the same zero-initialized biasless Linear(16, 32) projection, freeze trunk
modules 0..4, reset RNG identically after loading, and optimize the unchanged
transfer allocation + 0.05 BCE objective.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import time

import numpy as np
import torch
import torch.nn.functional as F

import mask_net as mn
import native_vocal as nv
import transfer_vocal as tv

ARCH = 'native_local_vocal_s11'
WARM_ARCH = 'native_vocal_grid_s8'
FINE_BINS_SUPPORT = 260
NATIVE_BINS = 129
ODD_BINS = 64
TRUNK_PREFIXES = ('0.', '1.', '2.', '3.', '4.')
META_KEYS = (
    'names', 'ctx', 'proj', 'hidden', 'neigh', 'tctx', 'dec',
    'layers', 'bidir', 'ctl_stride', 'tail_stride', 'uch', 'uhid', 'decide_late',
)


def sha(path):
    digest = hashlib.sha256()
    with open(path, 'rb') as f:
        for block in iter(lambda: f.read(1024 * 1024), b''):
            digest.update(block)
    return digest.hexdigest()


def json_hash(value):
    return hashlib.sha256(json.dumps(value, sort_keys=True, separators=(',', ':')).encode()).hexdigest()


def _stats_equal(a, b):
    if a is None and b is None:
        return True
    if not isinstance(a, dict) or not isinstance(b, dict) or set(a.keys()) != set(b.keys()):
        return False
    return all(np.array_equal(np.asarray(a[k]), np.asarray(b[k])) for k in a)


def _verify_base_metadata(base_ck, other_ck, label):
    for k in META_KEYS:
        if base_ck.get(k) != other_ck.get(k):
            raise ValueError(f'{label} metadata mismatch for {k!r}: {other_ck.get(k)!r} != {base_ck.get(k)!r}')
    if not _stats_equal(base_ck.get('feat_stats'), other_ck.get('feat_stats')):
        raise ValueError(f'{label} feat_stats do not match base_init')
    if not _stats_equal(base_ck.get('desc_stats'), other_ck.get('desc_stats')):
        raise ValueError(f'{label} desc_stats do not match base_init')
    base_state = base_ck.get('state', {})
    other_state = other_ck.get('state', {})
    base_trunk = {k: v for k, v in base_state.items() if k.startswith(TRUNK_PREFIXES)}
    other_trunk = {k: v for k, v in other_state.items() if k.startswith(TRUNK_PREFIXES)}
    if set(base_trunk.keys()) != set(other_trunk.keys()):
        raise ValueError(f'{label} trunk state keys do not match base_init')
    for k, v in base_trunk.items():
        if not torch.equal(v, other_trunk[k]):
            raise ValueError(f'{label} frozen trunk weight mismatch at {k}')


def _configure_trainable_and_rng(torch_mod, net, seed):
    for p in net.parameters():
        p.requires_grad_(True)
    for layer in list(net.modules)[:5]:
        for p in layer.parameters():
            p.requires_grad_(False)
    torch_mod.manual_seed(seed + 4129)


def _build_local_tap_manifest(net, tap_enabled, base_init_sha, warm_start_sha=None):
    return dict(
        arch=ARCH,
        enabled=bool(tap_enabled),
        tap_mode='on' if tap_enabled else 'off',
        native_head=True,
        warm_start_arch=WARM_ARCH,
        warm_start_sha256=warm_start_sha,
        base_init_sha256=base_init_sha,
        v1_in_channels=int(net.v1.in_channels),
        v1_out_channels=int(net.v1.out_channels),
        v1_kernel_size=int(net.v1.kernel_size[0]),
        v1_coarse_stride=int(net.v1.stride[0]),
        v1_fine_stride=2,
        v1_padding=int(net.v1.padding[0]),
        fine_bins_used=FINE_BINS_SUPPORT,
        native_bins=NATIVE_BINS,
        odd_bins=ODD_BINS,
        voc0_out_features=int(net.voc[0].out_features),
        projection_in_features=int(net.local_proj.in_features),
        projection_out_features=int(net.local_proj.out_features),
        projection_bias=net.local_proj.bias is not None,
        new_params=sum(p.numel() for p in net.local_proj.parameters()),
        total_params=sum(p.numel() for p in net.parameters()),
        trainable_params=sum(p.numel() for p in net.modules[5:].parameters()),
        residual_target='voc0_preact_odd_only_half_even_lanes',
    )


class FineLocalHead(nv.GridHead):
    """Native 3-lane head plus odd-only stride-2 v1 fine-phase residual tap into voc[0]."""

    def __init__(self, torch_mod, net, tap_enabled):
        if not (isinstance(net, mn.ConvNetSplit) and net.room and net.tail_stride == 1 and net.late == 0):
            raise ValueError('FineLocalHead requires ConvNetSplit(room=True, tail_stride=1, late=0)')
        if hasattr(net, 'local_proj') or len(net.modules) != 14:
            raise RuntimeError('FineLocalHead must be constructed once on an unexpanded ConvNetSplit')
        super().__init__(torch_mod, net, True)
        self.tap_enabled = bool(tap_enabled)
        device = self.mapping.device
        proj = torch_mod.nn.Linear(net.uch, net.voc[0].out_features, bias=False).to(device)
        with torch_mod.no_grad():
            proj.weight.zero_()
        net.local_proj = proj
        net.modules.append(proj)
        self.odd_mapping = self.mapping[1::2]
        self.odd_lanes = self.lanes[1::2]
        self._hook_handles = [
            net.v1.register_forward_hook(self.capture_v1),
            net.voc[0].register_forward_hook(self.capture_voc0),
        ]

    def capture_v1(self, module, inputs, output):
        self.outputs['v1_in'] = inputs[0]
        self.outputs['v1_raw'] = output

    def capture_voc0(self, module, inputs, output):
        self.outputs['voc0'] = output

    def logits(self, f):
        torch_mod, net = self.torch, self.net
        f = mn.standardize(torch_mod, f).clamp(-6, 6)
        with torch_mod.no_grad():
            x, tm, trunk = net.trunk(f)
        try:
            net.vocal_runs(f, x, tm)
        finally:
            head_out = self.outputs.pop('head', None)
            tail_out = self.outputs.pop('tail', None)
            v1_in = self.outputs.pop('v1_in', None)
            v1_raw = self.outputs.pop('v1_raw', None)
            voc0_preact = self.outputs.pop('voc0', None)
        if any(t is None for t in (head_out, tail_out, v1_in, v1_raw, voc0_preact)):
            raise RuntimeError('Missing expected forward hook captures')
        base_native_logits = (head_out + tail_out)[..., self.mapping, self.lanes]
        if self.tap_enabled:
            if v1_in.shape[-1] < FINE_BINS_SUPPORT:
                raise ValueError(f'Expected at least {FINE_BINS_SUPPORT} fine bins, got {v1_in.shape[-1]}')
            B, T = f.shape[:2]
            # First 260 fine bins cover kernel=8 receptive fields for native bins 0..128
            # (bin 128 reads fine bins 252..259) with no right zero-padded interior.
            fine_pre = F.conv1d(
                v1_in[:, :, :FINE_BINS_SUPPORT], net.v1.weight, net.v1.bias, stride=2, padding=4
            )[:, :, :NATIVE_BINS]
            fine_odd = torch_mod.tanh(fine_pre[:, :, 1::2])
            coarse_odd = torch_mod.tanh(v1_raw[:, :, self.odd_mapping])
            delta_odd = (fine_odd - coarse_odd).reshape(B, T, net.uch, ODD_BINS).transpose(-1, -2)
            tap_delta = net.local_proj(delta_odd)
            odd_preact = voc0_preact[..., self.odd_mapping, :]
            lane_w = net.voc[2].weight[self.odd_lanes]
            residual_odd = ((torch_mod.tanh(odd_preact + tap_delta) - torch_mod.tanh(odd_preact)) * lane_w).sum(-1)
            z_even = base_native_logits[..., 0::2]
            z_odd = base_native_logits[..., 1::2] + residual_odd
            z_odd_pad = torch_mod.cat([z_odd, z_odd.new_zeros(*z_odd.shape[:-1], 1)], -1)
            z = torch_mod.stack([z_even, z_odd_pad], -1).flatten(-2)[..., :NATIVE_BINS]
        else:
            z = base_native_logits
        return z, trunk[..., self.mapping, :]


def load_warm(base_init, warm_start, tap_enabled, seed=9):
    """Construct FineLocalHead once from C26 base_init and load T4 native warm-start (0..13)."""
    base_sha = sha(base_init)
    base_ck = torch.load(base_init, map_location='cpu', weights_only=False)
    warm_ck = torch.load(warm_start, map_location='cpu', weights_only=False)
    if not isinstance(warm_ck, dict) or warm_ck.get('arch') != WARM_ARCH:
        raise ValueError(f'Expected warm-start arch {WARM_ARCH!r}, got {warm_ck.get("arch")!r}')
    if warm_ck.get('local_tap_manifest') is not None:
        raise ValueError('Warm-start must be a T4 native checkpoint without local_tap_manifest')
    grid = warm_ck.get('native_grid_manifest')
    if not isinstance(grid, dict) or grid.get('native') is not True:
        raise ValueError('Warm-start missing native_grid_manifest.native=True')
    if grid.get('init_sha256') != base_sha:
        raise ValueError('Warm-start native_grid_manifest.init_sha256 does not match base_init')
    _verify_base_metadata(base_ck, warm_ck, 'warm_start')

    torch_mod = mn._torch()
    torch_mod.manual_seed(seed)
    _, net, roles, device = mn.load_model(base_init)
    if base_ck.get('feat_stats') and not _stats_equal(mn.FEAT_STATS, base_ck['feat_stats']):
        raise ValueError('mn.FEAT_STATS mismatch after loading base_init')
    head = FineLocalHead(torch_mod, net, tap_enabled)
    missing, unexpected = net.modules.load_state_dict(
        {k: v.to(device) for k, v in warm_ck['state'].items()}, strict=False
    )
    if unexpected or missing != ['14.weight']:
        raise ValueError(f'Warm-start state mismatch: missing={missing}, unexpected={unexpected}')
    _configure_trainable_and_rng(torch_mod, net, seed)
    return torch_mod, net, head, roles, device


def load_checkpoint(base_init, path, seed=9):
    """Load a saved native_local_vocal_s11 checkpoint strictly using its local_tap_manifest."""
    base_sha = sha(base_init)
    base_ck = torch.load(base_init, map_location='cpu', weights_only=False)
    ck = torch.load(path, map_location='cpu', weights_only=False)
    if not isinstance(ck, dict) or ck.get('arch') != ARCH:
        raise ValueError(f'Unsupported checkpoint arch {ck.get("arch")!r}; expected {ARCH!r}')
    grid = ck.get('native_grid_manifest')
    if not isinstance(grid, dict) or grid.get('native') is not True:
        raise ValueError('Checkpoint missing native_grid_manifest.native=True')
    if grid.get('init_sha256') != base_sha:
        raise ValueError('Checkpoint native_grid_manifest.init_sha256 does not match base_init')
    tap = ck.get('local_tap_manifest')
    if not isinstance(tap, dict) or not isinstance(tap.get('enabled'), bool):
        raise ValueError('Checkpoint missing valid local_tap_manifest with boolean enabled flag')
    if 'arch' in tap and tap['arch'] != ARCH:
        raise ValueError(f'Unsupported local_tap_manifest.arch {tap["arch"]!r}')
    if 'base_init_sha256' in tap and tap['base_init_sha256'] != base_sha:
        raise ValueError('Checkpoint local_tap_manifest.base_init_sha256 does not match base_init')
    if tap.get('projection_bias') not in (None, False):
        raise ValueError('Unsupported projection_bias in local_tap_manifest')
    if not isinstance(ck.get('state'), dict):
        raise ValueError('Checkpoint missing state dict')
    _verify_base_metadata(base_ck, ck, 'checkpoint')

    torch_mod = mn._torch()
    torch_mod.manual_seed(seed)
    _, net, roles, device = mn.load_model(base_init)
    if base_ck.get('feat_stats') and not _stats_equal(mn.FEAT_STATS, base_ck['feat_stats']):
        raise ValueError('mn.FEAT_STATS mismatch after loading base_init')
    head = FineLocalHead(torch_mod, net, tap['enabled'])
    # State tensor shapes alone do not identify the stride/crop/residual law.
    # Refuse a checkpoint declaring another operator under the same arch name.
    expected_tap = _build_local_tap_manifest(net, tap['enabled'], base_sha,
                                           tap.get('warm_start_sha256'))
    for key, expected in expected_tap.items():
        if key != 'warm_start_sha256' and tap.get(key) != expected:
            raise ValueError(f'Unsupported local_tap_manifest {key}: {tap.get(key)!r} != {expected!r}')
    net.modules.load_state_dict({k: v.to(device) for k, v in ck['state'].items()}, strict=True)
    net.modules.eval()
    _configure_trainable_and_rng(torch_mod, net, seed)
    return torch_mod, net, head, roles, device


def train(a):
    tv.library()
    tap_enabled = a.tap == 'on'
    torch_mod, net, head, roles, device = load_warm(a.init, a.start, tap_enabled, a.seed)
    _, merge = mn.parse_merge(nv.MERGE)
    tracks = [t for t in mn.load_split(a.cache)['train']
              if mn.npy_header(os.path.join(a.cache, t + '.npy'))[0][2] > 6 * mn.SR]
    real = [t for t in tracks if t.startswith(('musdb_', 'nin_', 'slakh_', 'yt_'))]
    if (not tracks or not real
            or not any(t.startswith(mn.ROCK_GTR) for t in tracks)
            or not any(t.startswith(('musdb_', 'nin_', 'vocalset_')) for t in tracks)):
        raise ValueError('Required train/real/guitar/vocal pool is empty')

    def batch(index):
        rng = np.random.default_rng(np.random.SeedSequence([a.seed, index]))
        x = mn.batch_windows(torch_mod, a.cache, real, 6., a.batch // 2, rng, 'cpu', merge)
        y = mn.rock_windows(torch_mod, a.cache, tracks, 6., a.batch - a.batch // 2, rng, 'cpu', merge, unrelated_p=.5)
        return torch_mod.cat([x, y])

    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=False)
    source = torch_mod.load(a.init, map_location='cpu', weights_only=False)
    base_init_sha = sha(a.init)
    warm_start_sha = sha(a.start)
    paths = [
        Path(__file__),
        Path(tv.__file__),
        Path(tv.__file__).with_name('transfer_ema.c'),
        Path(nv.__file__),
        Path(mn.__file__),
        Path(__file__).with_name('genre_eval.py'),
    ]
    sources = {p.name: sha(p) for p in paths}
    inventory = [
        [t, list(mn.npy_header(Path(a.cache) / (t + '.npy'))[0]),
         str(mn.npy_header(Path(a.cache) / (t + '.npy'))[1]),
         (Path(a.cache) / (t + '.npy')).stat().st_size]
        for t in tracks
    ]
    manifest = dict(
        native=True,
        seed=a.seed,
        steps=a.steps,
        batch=a.batch,
        lr=a.lr,
        loss='transfer',
        loss_params=tv.PARAMS,
        source_sha256=sources['local_vocal.py'],
        source_hashes=sources,
        loss_source_sha256=sources['transfer_vocal.py'],
        init_sha256=base_init_sha,
        warm_start_sha256=warm_start_sha,
        warm_start_arch=WARM_ARCH,
        cache_split_sha256=sha(Path(a.cache) / 'split.json'),
        cache_inventory_sha256=json_hash(inventory),
        cache_inventory_kind='train names/shapes/dtypes/bytes, NOT audio hash',
        train_tracks_sha256=json_hash(tracks),
        real_tracks_sha256=json_hash(real),
        grid='1024 sine / hop256 / two hops/control, centres256,512+512r',
        head=(
            'half-even three-lane native + odd-only fine local residual tap (on)'
            if tap_enabled else
            'half-even three-lane native + odd-only fine local residual tap (off)'
        ),
        trainable='all vocal branch (5..14); trunk (0..4) frozen',
        loader_seed='numpy SeedSequence([seed, zero-based job index])',
        gain_seed=a.seed + 4129,
        batch_fingerprints=[],
        torch_version=torch_mod.__version__,
        device=str(device),
        alphas={str(ms): tv.library().transfer_alpha(ms) for ms in (30., 300., 43.)},
        evaluation='skipped' if a.skip_eval else 'native_vocal.evaluate after training only',
    )
    manifest['loss_params_sha256'] = json_hash(manifest['loss_params'])
    manifest['paired_config_sha256'] = json_hash({
        k: manifest[k] for k in (
            'native', 'seed', 'steps', 'batch', 'lr', 'loss', 'loss_params_sha256',
            'init_sha256', 'warm_start_sha256', 'cache_split_sha256',
            'cache_inventory_sha256', 'train_tracks_sha256', 'real_tracks_sha256', 'source_hashes',
        )
    })
    local_tap_manifest = _build_local_tap_manifest(net, tap_enabled, base_init_sha, warm_start_sha)

    def write_manifest():
        payload = {**manifest, 'local_tap_manifest': local_tap_manifest}
        (out / 'manifest.json').write_text(json.dumps(payload, indent=2) + '\n')

    write_manifest()
    trainable = [p for p in net.parameters() if p.requires_grad]
    opt = torch_mod.optim.AdamW(trainable, lr=a.lr, weight_decay=0)
    scheduler = torch_mod.optim.lr_scheduler.CosineAnnealingLR(opt, a.steps)
    net.modules.train()
    if device == 'cuda':
        torch_mod.cuda.synchronize()
        torch_mod.cuda.reset_peak_memory_stats()
    start_time = time.perf_counter()
    with ThreadPoolExecutor(4) as executor:
        pending = [executor.submit(batch, i) for i in range(4)]
        for step in range(1, a.steps + 1):
            future = pending.pop(0)
            pending.append(executor.submit(batch, step + 3))
            stems = future.result().to(device)
            with torch_mod.no_grad():
                stems *= 10 ** (torch_mod.empty(stems.shape[0], stems.shape[1], 1, 1, device=device).uniform_(-6, 6) / 20)
                if step <= 2 or step % 1000 == 0 or step == a.steps:
                    digest = hashlib.sha256(stems[..., ::512].contiguous().cpu().numpy().tobytes()).hexdigest()
                    manifest['batch_fingerprints'].append([step, digest])
                    write_manifest()
                native = nv.targets(torch_mod, stems)
                target = tv.source_targets(stems, roles.vocals, native[0].shape[1])
            z, _ = head.logits(native[0])
            value = tv.objective('transfer', z, native, target, roles.vocals)
            if not torch_mod.isfinite(value):
                raise FloatingPointError(f'nonfinite loss at step {step}')
            opt.zero_grad(set_to_none=True)
            value.backward()
            if not tap_enabled and net.local_proj.weight.grad is not None:
                raise AssertionError('Control arm local_proj gradient must be None')
            torch_mod.nn.utils.clip_grad_norm_(trainable, 2, error_if_nonfinite=True)
            opt.step()
            scheduler.step()
            if step % 1000 == 0 or step == a.steps:
                torch_mod.save({
                    **source,
                    'arch': ARCH,
                    'state': net.modules.state_dict(),
                    'native_grid_manifest': manifest,
                    'transfer_manifest': manifest,
                    'local_tap_manifest': local_tap_manifest,
                    'step': step,
                    'opt': opt.state_dict(),
                    'scheduler': scheduler.state_dict(),
                }, out / 'last.pt')
                print('step', step, 'loss', float(value.detach()), 'seconds', round(time.perf_counter() - start_time), flush=True)
    if device == 'cuda':
        torch_mod.cuda.synchronize()
    timing = dict(
        seconds=time.perf_counter() - start_time,
        steps=a.steps,
        peak_cuda_bytes=torch_mod.cuda.max_memory_allocated() if device == 'cuda' else None,
    )
    (out / 'timing.json').write_text(json.dumps(timing, indent=2) + '\n')
    if not a.skip_eval:
        reports, rows = nv.evaluate(a, torch_mod, net, head, roles, device)
        (out / 'evaluation.json').write_text(json.dumps(reports, indent=2) + '\n')
        (out / 'evaluation_rows.json').write_text(json.dumps(rows, indent=2) + '\n')
    (out / 'DONE').write_text('local-phase research training complete; evaluation ' + manifest['evaluation'] + '\n')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--init', required=True, help='C26 base scalar checkpoint')
    p.add_argument('--start', required=True, help='T4_transfer native warm-start checkpoint')
    p.add_argument('--cache', required=True)
    p.add_argument('--tap', choices=('off', 'on'), required=True)
    p.add_argument('--out', required=True)
    p.add_argument('--steps', type=int, default=8000)
    p.add_argument('--batch', type=int, default=8)
    p.add_argument('--seed', type=int, default=9)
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
