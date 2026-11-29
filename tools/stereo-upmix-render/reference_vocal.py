#!/usr/bin/env python3
"""Paired Round 14 reference-operator vocal-head runner; never a production export.

Both `--loss control` and `--loss reference` warm-start from the same fixed BCE
T4_control checkpoint using the unchanged S11 OFF architecture (`tap_enabled=False`,
arch `native_local_vocal_s11`), freeze trunk modules 0..4, load the same fixed BCE
teacher via `vocal_checkpoint.load` in eval/no_grad mode, and use identical gained
mixture batches, RNG state, optimizer, scheduler, and readout (scale=1, bias=0).

`control` optimizes the current maximal-authority transfer allocation + 0.05 BCE.
`reference` replaces only the vocal allocation term with the factorized 3-channel
reference-vocal operator distance `Lref`, keeping `Lother` (weight 1.0) and the
0.05 native BCE anchor identical. Saved checkpoints contain student state only.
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

import local_vocal as lv
import mask_net as mn
import native_vocal as nv
import transfer_vocal as tv
import vocal_checkpoint as vc

PARAMS = dict(
    attack_ms=30.,
    release_ms=300.,
    stats_ms=43.,
    instrument_weight=1.,
    bce_anchor=.05,
    denominator_floor=1e-12,
    centre_fraction=1.,
    psi_limits=[.6, .9],
    low_hz=[150., 250.],
    high_hz=[4000., 6000.],
    initial_posterior=0.,
    stats_initial='first frame',
    voice_reference='sum(pv*a*(2*a*(s-sref)^2+(sqrt(2*s*(2-a*s))-sqrt(2*sref*(2-a*sref)))^2))/max(2*sum(pv),1e-12)',
    voice_control='sum((q(a)-q(w))^2*pv)/max(sum(q(a)^2*pv),1e-12)',
    other='sum(q(w)*po)/max(sum(q(a)*po),1e-12)',
    q='2*w*(2-w)',
    readout=dict(scale=1.0, bias=0.0, posthoc_calibration=False),
    reduction='per-example then batch mean; denominators floored at 1e-12',
    omitted=['gate', 'centre trim', 'rears', 'amp', 'cabin', 'OLA cross-frame terms'],
)

READOUT = dict(scale=1.0, bias=0.0, posthoc_calibration=False)


def _state_hash(state_dict):
    digest = hashlib.sha256()
    for key in sorted(state_dict.keys()):
        t = state_dict[key].detach().cpu().contiguous()
        digest.update(key.encode('utf-8'))
        digest.update(str(t.dtype).encode('utf-8'))
        digest.update(repr(tuple(t.shape)).encode('utf-8'))
        digest.update(t.numpy().tobytes())
    return digest.hexdigest()


def _trunk_hash(net):
    return _state_hash({
        k: v for k, v in net.modules.state_dict().items()
        if k.startswith(lv.TRUNK_PREFIXES)
    })


def _verify_fixed_bce_teacher(base_ck, teacher_ck, base_sha):
    if not isinstance(teacher_ck, dict) or teacher_ck.get('arch') != lv.WARM_ARCH:
        raise ValueError(f'Expected fixed BCE teacher arch {lv.WARM_ARCH!r}, got {teacher_ck.get("arch")!r}')
    if teacher_ck.get('local_tap_manifest') is not None:
        raise ValueError('Teacher must be a T4 native checkpoint without local_tap_manifest')
    grid = teacher_ck.get('native_grid_manifest')
    if not isinstance(grid, dict) or grid.get('native') is not True:
        raise ValueError('Teacher missing native_grid_manifest.native=True')
    if grid.get('init_sha256') != base_sha:
        raise ValueError('Teacher native_grid_manifest.init_sha256 does not match base_init')
    grid_loss = grid.get('loss')
    if grid_loss is not None and grid_loss != 'control':
        raise ValueError(f'Teacher must be fixed BCE (control), got native_grid_manifest.loss={grid_loss!r}')
    tm = teacher_ck.get('transfer_manifest')
    if isinstance(tm, dict) and tm.get('loss') not in (None, 'control'):
        raise ValueError(f'Teacher transfer_manifest.loss must be control, got {tm.get("loss")!r}')
    lv._verify_base_metadata(base_ck, teacher_ck, 'teacher')


def load_student_and_teacher(base_init, warm_start, teacher_path=None, seed=9):
    """Load paired S11 OFF student and frozen fixed-BCE teacher with full hash/metadata checks."""
    teacher_path = warm_start if teacher_path is None else teacher_path
    base_sha = lv.sha(base_init)
    warm_sha = lv.sha(warm_start)
    teacher_sha = lv.sha(teacher_path)
    if teacher_sha != warm_sha:
        raise ValueError(
            f'Teacher checkpoint ({teacher_sha}) must match warm-start BCE initial point ({warm_sha})'
        )

    base_ck = torch.load(base_init, map_location='cpu', weights_only=False)
    warm_ck = torch.load(warm_start, map_location='cpu', weights_only=False)
    teacher_ck = torch.load(teacher_path, map_location='cpu', weights_only=False)

    if 'merge' in base_ck:
        if warm_ck.get('merge') != base_ck.get('merge'):
            raise ValueError('warm_start merge does not match base_init')
        if teacher_ck.get('merge') != base_ck.get('merge'):
            raise ValueError('teacher merge does not match base_init')

    _verify_fixed_bce_teacher(base_ck, teacher_ck, base_sha)

    torch_mod, net, head, roles, device = lv.load_warm(base_init, warm_start, tap_enabled=False, seed=seed)
    t_torch, teacher_net, teacher_head, teacher_roles, t_device = vc.load(base_init, teacher_path, seed=seed)
    if t_torch is not torch_mod or str(t_device) != str(device):
        raise RuntimeError('Student/teacher device or torch module mismatch')
    if list(teacher_roles.names) != list(roles.names) or teacher_roles.vocals != roles.vocals:
        raise ValueError(f'Teacher roles {teacher_roles.names} do not match student roles {roles.names}')
    if base_ck.get('feat_stats') and not lv._stats_equal(mn.FEAT_STATS, base_ck['feat_stats']):
        raise ValueError('mn.FEAT_STATS mismatch after loading student and teacher')
    if base_ck.get('desc_stats') and not lv._stats_equal(mn.DESC_STATS, base_ck['desc_stats']):
        raise ValueError('mn.DESC_STATS mismatch after loading student and teacher')

    teacher_net.modules.eval()
    for p in teacher_net.parameters():
        p.requires_grad_(False)

    student_state = net.modules.state_dict()
    teacher_state = teacher_net.modules.state_dict()
    for k, tv_tensor in teacher_state.items():
        if k not in student_state or not torch_mod.equal(student_state[k], tv_tensor):
            raise ValueError(f'Initial student/teacher state mismatch at {k}')
    if float(net.local_proj.weight.detach().abs().sum()) != 0.0:
        raise ValueError('S11 OFF student local_proj.weight must initialize to exact zero')

    # Reset RNG identically after all loading and verification so both arms match.
    torch_mod.manual_seed(seed + 4129)

    info = dict(
        base_init_sha256=base_sha,
        warm_start_sha256=warm_sha,
        teacher_sha256=teacher_sha,
        teacher_arch=teacher_ck.get('arch'),
        teacher_loss=teacher_ck.get('native_grid_manifest', {}).get('loss', 'control'),
        teacher_state_sha256=_state_hash(teacher_state),
        trunk_state_sha256=_trunk_hash(net),
        roles=list(roles.names),
        vocal_role_index=int(roles.vocals),
    )
    return torch_mod, net, head, roles, device, teacher_net, teacher_head, info


def factorized_operator_distance(s, s_ref, a):
    """Exact factorized per-bin operator error D without sqrt(a) or silent clamping.

    D = a * [2*a*(s - s_ref)^2 + (sqrt(2*s*(2 - a*s)) - sqrt(2*s_ref*(2 - a*s_ref)))^2].
    Evaluates sqrt only on indexed `a > 0` entries so `a == 0` (including `s == s_ref == 0`)
    yields exact zero loss and zero student gradient without eager invalid-sqrt evaluation.
    Explicitly fails if post-EMA s or s_ref underflows to <= 0 on positive authority.
    """
    if s.shape != s_ref.shape or s.shape != a.shape:
        raise ValueError(f'Shape mismatch: s={tuple(s.shape)}, s_ref={tuple(s_ref.shape)}, a={tuple(a.shape)}')
    if not (torch.isfinite(s).all() and torch.isfinite(s_ref).all() and torch.isfinite(a).all()):
        raise FloatingPointError('Nonfinite s, s_ref, or authority a in factorized_operator_distance')
    if ((a < 0) | (a > 1)).any():
        raise ValueError('Authority a must lie in [0, 1]')

    pos_auth = a > 0
    bad_s_pos = pos_auth & (s <= 0)
    if bad_s_pos.any():
        raise FloatingPointError(
            f'Student post-EMA posterior underflowed to <= 0 on {int(bad_s_pos.sum())} '
            f'positive-authority bins (min={float(s[pos_auth].min()):.3e}, dtype={s.dtype})'
        )
    bad_ref_pos = pos_auth & (s_ref <= 0)
    if bad_ref_pos.any():
        raise FloatingPointError(
            f'Teacher post-EMA posterior underflowed to <= 0 on {int(bad_ref_pos.sum())} '
            f'positive-authority bins (min={float(s_ref[pos_auth].min()):.3e}, dtype={s_ref.dtype})'
        )

    result = s * 0
    if pos_auth.any():
        a_pos = a[pos_auth]
        s_pos = s[pos_auth]
        sr_pos = s_ref[pos_auth]
        if ((2 - a_pos * s_pos) <= 0).any() or ((2 - a_pos * sr_pos) <= 0).any():
            raise FloatingPointError('Nonpositive (2 - a*s) factor in factorized_operator_distance')
        h_s = torch.sqrt(2 * s_pos * (2 - a_pos * s_pos))
        h_ref = torch.sqrt(2 * sr_pos * (2 - a_pos * sr_pos))
        result[pos_auth] = a_pos * (2 * a_pos * (s_pos - sr_pos).square() + (h_s - h_ref).square())
    return result


def compute_components(logits, teacher_logits, native, target, vocal_role, s_ref=None):
    """Compute differentiable objective components and numerical floor/zero counts."""
    a, pv, po = target
    if s_ref is None:
        if teacher_logits is None:
            raise ValueError('Either teacher_logits or precomputed detached s_ref is required')
        with torch.no_grad():
            s_ref = tv.ema(teacher_logits.sigmoid()).detach()
    else:
        s_ref = s_ref.detach()

    s = tv.ema(logits.sigmoid())
    D = factorized_operator_distance(s, s_ref, a)
    w = a * s
    qmax = 2 * a * (2 - a)
    q = 2 * w * (2 - w)

    dims = (1, 2)
    floor = PARAMS['denominator_floor']

    pv_sum = pv.sum(dims)
    po_sum = po.sum(dims)
    lref_den_raw = 2 * pv_sum
    voice_max_den_raw = (qmax.square() * pv).sum(dims)
    other_den_raw = (qmax * po).sum(dims)

    lref = ((pv * D).sum(dims) / lref_den_raw.clamp_min(floor)).mean()
    voice_max = (((qmax - q).square() * pv).sum(dims) / voice_max_den_raw.clamp_min(floor)).mean()
    other = ((q * po).sum(dims) / other_den_raw.clamp_min(floor)).mean()

    _, irm, weight, _, ctr = native
    bce = nv.objective(torch, logits, irm, weight, ctr, vocal_role)

    with torch.no_grad():
        a_zero_bins = a == 0
        counts = dict(
            lref_den_floor_examples=int((lref_den_raw < floor).sum()),
            voice_max_den_floor_examples=int((voice_max_den_raw < floor).sum()),
            other_den_floor_examples=int((other_den_raw < floor).sum()),
            pv_zero_examples=int((pv_sum == 0).sum()),
            po_zero_examples=int((po_sum == 0).sum()),
            a_zero_examples=int(a_zero_bins.all(dim=dims).sum()),
            a_zero_fraction=float(a_zero_bins.float().mean()),
            batch_size=int(logits.shape[0]),
        )
    return dict(lref=lref, voice_max=voice_max, other=other, bce=bce, s=s, s_ref=s_ref, counts=counts)


def objective(loss_mode, logits, teacher_logits, native, target, vocal_role, s_ref=None):
    """Return total scalar objective for `control` or `reference` arm."""
    comp = compute_components(logits, teacher_logits, native, target, vocal_role, s_ref=s_ref)
    if loss_mode == 'control':
        primary = comp['voice_max']
    elif loss_mode == 'reference':
        primary = comp['lref']
    else:
        raise ValueError(f'Unsupported loss mode: {loss_mode!r}')
    return primary + PARAMS['instrument_weight'] * comp['other'] + PARAMS['bce_anchor'] * comp['bce']


def _grad_norm_of(loss_tensor, params):
    grads = torch.autograd.grad(loss_tensor, params, retain_graph=True, allow_unused=True)
    sq = sum(g.detach().square().sum() for g in grads if g is not None)
    if isinstance(sq, (int, float)):
        return float(sq) ** 0.5
    return float(sq.sqrt())


def train(a, sample_grad_norms=True):
    tv.library()
    torch_mod, net, head, roles, device, teacher_net, teacher_head, info = load_student_and_teacher(
        a.init, a.start, a.teacher, seed=a.seed
    )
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
    paths = [
        Path(__file__),
        Path(lv.__file__),
        Path(vc.__file__),
        Path(tv.__file__),
        Path(tv.__file__).with_name('transfer_ema.c'),
        Path(nv.__file__),
        Path(mn.__file__),
        Path(__file__).with_name('genre_eval.py'),
    ]
    sources = {p.name: lv.sha(p) for p in paths}
    inventory = [
        [t, list(mn.npy_header(Path(a.cache) / (t + '.npy'))[0]),
         str(mn.npy_header(Path(a.cache) / (t + '.npy'))[1]),
         (Path(a.cache) / (t + '.npy')).stat().st_size]
        for t in tracks
    ]
    loss_params = (
        {
            **PARAMS,
            'arm_voice_term': 'reference',
            'voice': PARAMS['voice_reference'],
        }
        if a.loss == 'reference' else
        {
            **PARAMS,
            'arm_voice_term': 'control',
            'voice': PARAMS['voice_control'],
        }
    )
    manifest = dict(
        native=True,
        tap_enabled=False,
        seed=a.seed,
        steps=a.steps,
        batch=a.batch,
        lr=a.lr,
        loss=a.loss,
        loss_params=loss_params,
        readout=READOUT,
        source_sha256=sources['reference_vocal.py'],
        source_hashes=sources,
        loss_source_sha256=sources['reference_vocal.py'] if a.loss == 'reference' else sources['transfer_vocal.py'],
        init_sha256=info['base_init_sha256'],
        warm_start_sha256=info['warm_start_sha256'],
        warm_start_arch=lv.WARM_ARCH,
        teacher_sha256=info['teacher_sha256'],
        teacher_arch=info['teacher_arch'],
        teacher_loss=info['teacher_loss'],
        teacher_state_sha256=info['teacher_state_sha256'],
        trunk_state_sha256=info['trunk_state_sha256'],
        roles=info['roles'],
        vocal_role_index=info['vocal_role_index'],
        merge=nv.MERGE,
        cache_split_sha256=lv.sha(Path(a.cache) / 'split.json'),
        cache_inventory_sha256=lv.json_hash(inventory),
        cache_inventory_kind='train names/shapes/dtypes/bytes, NOT audio hash',
        train_tracks_sha256=lv.json_hash(tracks),
        real_tracks_sha256=lv.json_hash(real),
        grid='1024 sine / hop256 / two hops/control, centres256,512+512r',
        head='half-even three-lane native + odd-only fine local residual tap (off)',
        trainable='all vocal branch (5..13; 14 unused in OFF graph); trunk (0..4) frozen',
        loader_seed='numpy SeedSequence([seed, zero-based job index])',
        gain_seed=a.seed + 4129,
        batch_fingerprints=[],
        step_metrics=[],
        baselines=dict(
            readout=READOUT,
            initial_student_teacher_max_weight_diff=0.0,
            initial_local_proj_abs_sum=0.0,
            teacher_state_sha256=info['teacher_state_sha256'],
            trunk_state_sha256=info['trunk_state_sha256'],
        ),
        floor_and_zero_totals=dict(
            total_examples=0,
            lref_den_floor_examples=0,
            voice_max_den_floor_examples=0,
            other_den_floor_examples=0,
            pv_zero_examples=0,
            po_zero_examples=0,
            a_zero_examples=0,
            a_zero_fraction_sum=0.0,
        ),
        torch_version=torch_mod.__version__,
        device=str(device),
        alphas={str(ms): tv.library().transfer_alpha(ms) for ms in (30., 300., 43.)},
        evaluation=(
            'skipped' if a.skip_eval else
            'native_vocal.evaluate after training only (raw z, scale=1.0, bias=0.0, no post-hoc calibration)'
        ),
    )
    manifest['loss_params_sha256'] = lv.json_hash(manifest['loss_params'])
    manifest['paired_config_sha256'] = lv.json_hash({
        k: manifest[k] for k in (
            'native', 'tap_enabled', 'seed', 'steps', 'batch', 'lr',
            'init_sha256', 'warm_start_sha256', 'teacher_sha256',
            'teacher_state_sha256', 'trunk_state_sha256', 'roles', 'merge',
            'readout', 'cache_split_sha256', 'cache_inventory_sha256',
            'train_tracks_sha256', 'real_tracks_sha256', 'source_hashes',
        )
    })
    local_tap_manifest = lv._build_local_tap_manifest(
        net, False, info['base_init_sha256'], info['warm_start_sha256']
    )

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
                stems *= 10 ** (
                    torch_mod.empty(stems.shape[0], stems.shape[1], 1, 1, device=device).uniform_(-6, 6) / 20
                )
                sampled = step <= 2 or step % 500 == 0 or step == a.steps
                if sampled:
                    digest = hashlib.sha256(stems[..., ::512].contiguous().cpu().numpy().tobytes()).hexdigest()
                    manifest['batch_fingerprints'].append([step, digest])
                native = nv.targets(torch_mod, stems)
                target = tv.source_targets(stems, roles.vocals, native[0].shape[1])
                teacher_z, _ = teacher_head.logits(native[0])
                s_ref = tv.ema(teacher_z.sigmoid()).detach()

            z, _ = head.logits(native[0])
            comp = compute_components(z, teacher_z, native, target, roles.vocals, s_ref=s_ref)
            primary = comp['voice_max'] if a.loss == 'control' else comp['lref']
            other_term = PARAMS['instrument_weight'] * comp['other']
            bce_term = PARAMS['bce_anchor'] * comp['bce']
            value = primary + other_term + bce_term
            if not torch_mod.isfinite(value):
                raise FloatingPointError(f'nonfinite loss at step {step}')

            grad_norms = None
            if sampled and sample_grad_norms:
                grad_norms = dict(
                    grad_norm_primary=_grad_norm_of(primary, trainable),
                    grad_norm_other=_grad_norm_of(other_term, trainable),
                    grad_norm_bce_raw=_grad_norm_of(comp['bce'], trainable),
                    grad_norm_bce_weighted=_grad_norm_of(bce_term, trainable),
                )

            opt.zero_grad(set_to_none=True)
            value.backward()
            if net.local_proj.weight.grad is not None:
                raise AssertionError('S11 OFF local_proj gradient must be None')
            total_grad_norm = float(torch_mod.nn.utils.clip_grad_norm_(trainable, 2, error_if_nonfinite=True))

            counts = comp['counts']
            totals = manifest['floor_and_zero_totals']
            totals['total_examples'] += counts['batch_size']
            totals['lref_den_floor_examples'] += counts['lref_den_floor_examples']
            totals['voice_max_den_floor_examples'] += counts['voice_max_den_floor_examples']
            totals['other_den_floor_examples'] += counts['other_den_floor_examples']
            totals['pv_zero_examples'] += counts['pv_zero_examples']
            totals['po_zero_examples'] += counts['po_zero_examples']
            totals['a_zero_examples'] += counts['a_zero_examples']
            totals['a_zero_fraction_sum'] += counts['a_zero_fraction']

            if sampled:
                entry = dict(
                    step=step,
                    lr=float(opt.param_groups[0]['lr']),
                    loss=float(value.detach()),
                    primary=float(primary.detach()),
                    lref=float(comp['lref'].detach()),
                    voice_max=float(comp['voice_max'].detach()),
                    other=float(comp['other'].detach()),
                    bce_anchor=float(comp['bce'].detach()),
                    grad_norm_total_pre_clip=total_grad_norm,
                    **counts,
                )
                if grad_norms is not None:
                    entry.update(grad_norms)
                if step == 1:
                    manifest['baselines']['step1_pre_update'] = dict(entry)
                manifest['step_metrics'].append(entry)
                write_manifest()

            opt.step()
            scheduler.step()

            if step % 1000 == 0 or step == a.steps:
                torch_mod.save({
                    **source,
                    'arch': lv.ARCH,
                    'state': net.modules.state_dict(),
                    'native_grid_manifest': manifest,
                    'transfer_manifest': manifest,
                    'local_tap_manifest': local_tap_manifest,
                    'step': step,
                    'opt': opt.state_dict(),
                    'scheduler': scheduler.state_dict(),
                }, out / 'last.pt')
                print(
                    'step', step, 'loss', float(value.detach()),
                    'lref', float(comp['lref'].detach()),
                    'voice_max', float(comp['voice_max'].detach()),
                    'other', float(comp['other'].detach()),
                    'bce', float(comp['bce'].detach()),
                    'seconds', round(time.perf_counter() - start_time),
                    flush=True,
                )

    if device == 'cuda':
        torch_mod.cuda.synchronize()

    teacher_after_sha = _state_hash(teacher_net.modules.state_dict())
    trunk_after_sha = _trunk_hash(net)
    if teacher_after_sha != info['teacher_state_sha256']:
        raise RuntimeError('Teacher weights mutated during training')
    if trunk_after_sha != info['trunk_state_sha256']:
        raise RuntimeError('Frozen student trunk weights mutated during training')
    if float(net.local_proj.weight.detach().abs().sum()) != 0.0:
        raise RuntimeError('Inert S11 OFF local_proj.weight mutated during training')

    manifest['teacher_state_after_sha256'] = teacher_after_sha
    manifest['trunk_state_after_sha256'] = trunk_after_sha
    manifest['floor_and_zero_totals']['a_zero_fraction_mean'] = (
        manifest['floor_and_zero_totals']['a_zero_fraction_sum'] / max(a.steps, 1)
    )
    write_manifest()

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
    (out / 'DONE').write_text(
        f'reference-operator research training ({a.loss}) complete; evaluation {manifest["evaluation"]}\n'
    )


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--loss', choices=('control', 'reference'), required=True)
    p.add_argument('--init', required=True, help='C26 base scalar checkpoint')
    p.add_argument('--start', required=True, help='T4_control native fixed-BCE warm-start checkpoint')
    p.add_argument('--teacher', help='Optional fixed-BCE teacher path (must match --start)')
    p.add_argument('--cache', required=True)
    p.add_argument('--out', required=True)
    p.add_argument('--steps', type=int, default=2000)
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
