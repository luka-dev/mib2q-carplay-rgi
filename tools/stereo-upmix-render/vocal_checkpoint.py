#!/usr/bin/env python3
"""Strict research vocal-head loader; production exporters remain separate."""
import hashlib
import math
from pathlib import Path
import native_vocal as nv


def verify_calibration(report, base_init, checkpoints):
    """A frozen bias belongs to these exact checkpoint bytes, not just a base."""
    expected=report.get('checkpoint_hashes',{})
    for label,path in {'init':base_init,**checkpoints}.items():
        actual=hashlib.sha256(Path(path).read_bytes()).hexdigest()
        if expected.get(label)!=actual:
            raise ValueError(f'Calibration checkpoint mismatch for {label}')
    for key in ('bias','control_bias','reference_bias'):
        value=report[key] if key=='bias' else report.get(key,0.)
        if not math.isfinite(float(value)):
            raise ValueError(f'Nonfinite calibration {key}')


def load(base_init, path, seed=8):
    import torch
    ck=torch.load(path,map_location='cpu',weights_only=False)
    manifest=ck.get('native_grid_manifest',{})
    if manifest:
        assert manifest['init_sha256']==hashlib.sha256(Path(base_init).read_bytes()).hexdigest(), 'base initialization mismatch'
    arch=ck.get('arch')
    if (isinstance(arch,str) and arch.startswith('native_local_vocal')) or ck.get('local_tap_manifest') is not None:
        import local_vocal
        return local_vocal.load_checkpoint(base_init,path,seed=seed)
    if arch not in ('conv2048s','native_vocal_grid_s8'):
        raise ValueError(f'Unsupported research vocal-head architecture: {arch!r}')
    torch,net,head,roles,device=nv.load(base_init,bool(manifest.get('native',False)),seed)
    net.modules.load_state_dict(ck['state'],strict=True)
    return torch,net,head,roles,device
