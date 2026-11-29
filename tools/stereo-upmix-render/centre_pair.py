#!/usr/bin/env python3
"""Frozen coarse/native checkpoints through the captured C centre SUBSYSTEM.

True-stem PCM contributions share each mixture-derived operator. Original stereo
is the subsystem boundary: no rear subtraction, front anchor, output guard,
limiter, amplifier or cabin. This cannot approve a production sound change.
Song partitions reuse development material. Default calibration never uses check
songs; an optional reference supplies a common C-voice target for both fitted
arms. --fixed-readout instead keeps every arm at scale1/bias0 without fitting or
matching. Legacy coarse/native labels name N0/N1, not necessarily architecture.
"""
import argparse
import hashlib
import json
from pathlib import Path
import numpy as np
import centre_replay as cr
import native_vocal as nv
import vocal_checkpoint as vc
import mask_net as mn
from native_pair_report import finite


def spectrum(x, n):
    x = np.pad(x, ((0, 0), (256, 0)))
    frames = np.lib.stride_tricks.sliding_window_view(x, 1024, axis=1)[:, ::256][:, :2*n]
    win = np.sin(np.pi*(np.arange(1024)+.5)/1024)
    return np.ascontiguousarray(np.fft.rfft(frames*win, axis=-1).transpose(1, 0, 2), dtype=np.complex64)


def controls(logits, others, bias):
    v = 1/(1+np.exp(-np.clip(logits+bias, -70, 70)))
    return np.stack((v, others[..., -1], v+others.sum(-1)), axis=1).astype(np.float32)


def energy(x):
    # Boundaries exclude cold start and final unsupported frames. Four-second
    # interior for a six-second input; no per-arm gain or time alignment.
    return float(np.sum(np.asarray(x[48000:5*48000], dtype=np.float64)**2))


def evaluate(lib, item, arm, bias=0., detailed=False):
    logits, nonvocal = item['heads'][arm]
    y, wg, trace = cr.run(lib, item['mix'], controls(logits, nonvocal, bias))
    vy, oy = cr.replay(item['v'], wg), cr.replay(item['o'], wg)
    actual, vpcm, opcm = cr.istft(y), cr.istft(vy), cr.istft(oy)
    numerator = energy(vpcm[:, 2])
    result = dict(voice=numerator/item['vden'] if item['vden'] > 1e-10 else None,
                  instrument=energy(opcm[:, 2])/item['oden'] if item['oden'] > 1e-10 else None)
    if detailed:
        diff = actual-vpcm-opcm
        result.update(reconstruction_relative_rms=float(np.sqrt(np.sum(diff**2)/(np.sum(actual**2)+1e-30))),
                      reconstruction_max_abs=float(np.max(abs(diff))),
                      spectral_reconstruction_max_abs=float(np.max(abs(y-vy-oy))),
                      gate_open_fraction=float(np.mean(trace[:, 0] > .99)),
                      voice_front=energy(vpcm[:, :2])/item['vden'] if item['vden'] > 1e-10 else None,
                      centre_voice_energy=numerator, centre_instrument_energy=energy(opcm[:, 2]))
        # Source-selected active100ms vocal blocks; report all, not only winners.
        src = item['vpcm']
        env = np.array([np.sum(src[i:i+4800]**2) for i in range(48000, 5*48000, 4800)])
        active = env > max(float(env.max())*.01, 1e-12)
        result['active_100ms'] = [dict(start_seconds=1+.1*i, source_voice_energy=float(env[i]), centre_voice_energy=float(np.sum(vpcm[48000+i*4800:48000+(i+1)*4800, 2]**2)),
                                             front_voice_energy=float(np.sum(vpcm[48000+i*4800:48000+(i+1)*4800, :2]**2))) for i in np.flatnonzero(active)]
    return result


def mean_voice(lib, items, tracks, bias, arm='N1'):
    values = [evaluate(lib, item, arm, bias)['voice'] for t,item in items.items() if t in tracks]
    return float(np.mean([v for v in values if v is not None]))


def fit_bias(lib, items, fit, target, arm='N1'):
    # Observe the actual curve rather than silently assuming the section latch
    # leaves rendered voice monotonic. All curve points use fit songs only.
    curve = [(b, mean_voice(lib, items, fit, b, arm)) for b in (-2., -1., -.5, -.25, 0., .25, .5, 1., 2.)]
    # New losses can shift logits outside the original +/-2 range. Expand
    # using FIT SONGS only; record every extra point and keep the same target.
    for edge in (4., 8., 16., 32.):
        if min(v for _,v in curve) <= target <= max(v for _,v in curve):
            break
        if target < min(v for _,v in curve):
            curve.append((-edge, mean_voice(lib, items, fit, -edge, arm)))
        else:
            curve.append((edge, mean_voice(lib, items, fit, edge, arm)))
    curve.sort()
    print('fit curve', curve, 'target', target, flush=True)
    assert all(y[1] >= x[1]-1e-8 for x,y in zip(curve, curve[1:])), 'nonmonotone rendered calibration'
    brackets = [(x,y) for x,y in zip(curve, curve[1:]) if x[1] <= target <= y[1]]
    assert brackets, 'rendered target not bracketed'
    lo, hi = brackets[0][0][0], brackets[0][1][0]
    for i in range(18):
        mid = (lo+hi)/2; value = mean_voice(lib, items, fit, mid, arm)
        curve.append((mid, value))
        ordered = sorted(curve)
        assert all(y[1] >= x[1]-1e-8 for x,y in zip(ordered, ordered[1:])), 'nonmonotone rendered refinement'
        if value < target: lo = mid
        else: hi = mid
        print('fit', i, mid, value, flush=True)
    bias, value = min(curve, key=lambda p:abs(p[1]-target))
    return bias, value, curve


def main(a):
    import torch
    fixed_readout = bool(getattr(a, 'fixed_readout', False))
    if fixed_readout and (not a.reference or a.reference_bias != 0.):
        raise ValueError('Fixed-zero readout requires an explicit reference at bias zero')
    out = Path(a.out); out.mkdir(parents=True, exist_ok=False)
    lib = cr.build(a.source, out/'build'); cr.self_test(lib)
    prior = json.loads(Path(a.partition).read_text())['selection']
    fit, check = prior['fit_tracks'], prior['check_tracks']
    if a.smoke:
        fit, check = fit[:2], check[:2]
    _, merge = mn.parse_merge(nv.MERGE)
    items = {}
    models = [('N0', a.coarse), ('N1', a.native)] + ([('R', a.reference)] if a.reference else [])
    for arm, checkpoint in models:
        ck = torch.load(checkpoint, map_location='cpu', weights_only=False)
        torch, net, head, roles, device = vc.load(a.init, checkpoint, 8)
        assert ck['native_grid_manifest']['init_sha256'] == hashlib.sha256(Path(a.init).read_bytes()).hexdigest()
        net.modules.eval()
        assert roles.names == ['vocals', 'drum_core', 'bass', 'other'], roles.names
        for track in sorted(fit+check):
            path = Path(a.cache)/(track+'.npy')
            assert mn.npy_header(str(path))[0][2] >= 6*mn.SR, ('short excerpt', track)
            start, n = mn.dev_excerpt(str(path), 6*mn.SR), 6*mn.SR
            stems = mn.merge_groups(mn.expand_slots(mn.read_window(str(path), start, n)), merge).astype(np.float32)/32768
            with torch.no_grad():
                features, _, _, _, _ = nv.targets(torch, torch.as_tensor(stems[None], device=device))
                logits, trunk = head.logits(features)
                z = logits[0].cpu().numpy(); probabilities = torch.sigmoid(trunk)[0].cpu().numpy()
                others = probabilities[..., [i for i in range(len(roles.names)) if i != roles.vocals]]
            if track not in items:
                v, o = stems[roles.vocals], np.sum(np.delete(stems, roles.vocals, axis=0), axis=0)
                assert 2*len(z)*256+768 <= v.shape[-1], ('right frame support', track)
                V, O = spectrum(v, len(z)), spectrum(o, len(z))
                source_error = float(np.max(abs(cr.istft(V)[48000:5*48000]-v.T[48000:5*48000])))
                assert source_error < 1e-6, source_error
                items[track] = dict(source_ola_max_abs=source_error, start=int(start), v=V, o=O, mix=V+O, vpcm=v.T,
                                    vden=energy(v.T), oden=energy(o.T), heads={})
            item = items[track]
            item['heads'][arm] = z, others
        del net, head
        print('inference', arm, len(items), flush=True)
    control_uncalibrated = {t:evaluate(lib, item, 'N0', detailed=True) for t,item in items.items()}
    uncalibrated = {t:evaluate(lib, item, 'N1', detailed=True) for t,item in items.items()}
    reference = ({t:evaluate(lib, item, 'R', a.reference_bias, detailed=True) for t,item in items.items()}
                 if a.reference else control_uncalibrated)
    target = float(np.mean([v['voice'] for t,v in reference.items() if t in fit and v['voice'] is not None]))
    if fixed_readout:
        control_bias, control_value = 0., mean_voice(lib, items, fit, 0., 'N0')
        control_curve, baseline = [(0., control_value)], control_uncalibrated
    elif a.reference:
        control_bias, control_value, control_curve = fit_bias(lib, items, fit, target, 'N0')
        baseline = {t:evaluate(lib, item, 'N0', control_bias, detailed=True) for t,item in items.items()}
    else:
        control_bias, control_value, control_curve, baseline = 0., target, [(0.,target)], control_uncalibrated
    if fixed_readout:
        bias, value = 0., mean_voice(lib, items, fit, 0., 'N1')
        curve = [(0., value)]
    else:
        bias, value, curve = fit_bias(lib, items, fit, target, 'N1')
    candidate = {t:evaluate(lib, item, 'N1', bias, detailed=True) for t,item in items.items()}
    rows = {t:dict(source_ola_max_abs=items[t]['source_ola_max_abs'], start=items[t]['start'], partition='fit' if t in fit else 'check',
                   coarse=baseline[t], native=candidate[t], native_uncalibrated=uncalibrated[t],
                   coarse_uncalibrated=control_uncalibrated[t], reference=reference[t]) for t in items}
    summary = dict(scope=__doc__, bias=bias, control_bias=control_bias, fit_target=target, fit_achieved=value, fit_curve=curve,
                   fit_control_achieved=control_value, control_fit_curve=control_curve, fit_bisection_steps=0 if fixed_readout else 18,
                   readout_policy='fixed_zero_no_fit' if fixed_readout else 'fit_mean_Cvoice',
                   observed_Cvoice_on_original_fit_partition=dict(N0=control_value,N1=value,R=target),
                   legacy_fit_fields_note=('Compatibility names only: fit_target is the reference mean; fit_achieved and fit_control_achieved are observed zero-offset means. No fitting or matching occurred.'
                                           if fixed_readout else 'Means observed after fitting offsets on the original fit partition.'),
                   reference_checkpoint=a.reference, reference_bias=a.reference_bias,
                   fit_tracks=fit, check_tracks=check, source_hashes=json.loads((out/'build/source_hashes.json').read_text()),
                   checkpoint_hashes={k:hashlib.sha256(Path(v).read_bytes()).hexdigest() for k,v in [('init',a.init)]+models},
                   groups={}, reference_groups={})
    for group, tracks in [('fit',fit), ('check',check)]:
        summary['groups'][group] = {}
        for key in ('voice','instrument','voice_front'):
            pairs = [(baseline[t][key], candidate[t][key]) for t in tracks if baseline[t][key] is not None and candidate[t][key] is not None]
            c,n = np.asarray(pairs).T
            summary['groups'][group][key] = dict(songs=len(c), coarse_mean=float(c.mean()), native_mean=float(n.mean()),
                mean_delta=float((n-c).mean()), worst_delta=float((n-c).min()), best_delta=float((n-c).max()))
    for group, tracks in [('fit',fit), ('check',check)]:
        summary['reference_groups'][group] = {}
        for key in ('voice','instrument','voice_front'):
            summary['reference_groups'][group][key] = {}
            for arm, table in [('N0',baseline), ('N1',candidate)]:
                pairs = [(reference[t][key],table[t][key]) for t in tracks
                         if reference[t][key] is not None and table[t][key] is not None]
                r,c = np.asarray(pairs).T
                summary['reference_groups'][group][key][arm] = dict(songs=len(r),reference_mean=float(r.mean()),
                    candidate_mean=float(c.mean()),mean_delta=float((c-r).mean()))
    (out/'rows.json').write_text(json.dumps(finite(rows), indent=2, allow_nan=False)+'\n')
    (out/'summary.json').write_text(json.dumps(finite(summary), indent=2, allow_nan=False)+'\n')
    (out/'DONE').write_text('subsystem paired replay complete; not whole-system validation\n')
    print(json.dumps(finite(summary['groups']), indent=2, allow_nan=False), flush=True)


if __name__ == '__main__':
    p=argparse.ArgumentParser(description=__doc__)
    for key in ('init','coarse','native','cache','source','partition','out'):
        p.add_argument('--'+key, required=True)
    p.add_argument('--smoke', action='store_true')
    p.add_argument('--reference', help='External reference: default fits both arms to its mean Cvoice; --fixed-readout performs no fitting')
    p.add_argument('--reference-bias', type=float, default=0.)
    p.add_argument('--fixed-readout', action='store_true', help='Both arms and explicit reference stay at scale1/bias0; no fitting')
    main(p.parse_args())
