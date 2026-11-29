#!/usr/bin/env python3
"""Export source-selected diagnostic PCM for the isolated centre subsystem.

Default: first six check songs in the pre-existing deterministic partition, chosen
before seeing circuit results. --all-check exports the complete check partition. Same model readout fitted by centre_pair. No
upstream scene, rear subtraction, guard, limiter or cabin. Not a release render.
"""
import argparse
import hashlib
import json
from pathlib import Path
import numpy as np
import centre_pair as cp
import centre_replay as cr
import mask_net as mn
import native_vocal as nv
import vocal_checkpoint as vc


def main(a):
    out = Path(a.out); out.mkdir(parents=True, exist_ok=False)
    report = json.loads(Path(a.report).read_text())
    models=[('N0',a.coarse,report.get('control_bias',0.)),('N1',a.native,report['bias'])]
    if a.reference:
        models.append(('R',a.reference,report.get('reference_bias',0.)))
    vc.verify_calibration(report,a.init,{k:path for k,path,_ in models})
    selected = report['check_tracks'] if a.all_check else report['check_tracks'][:6]
    lib = cr.build(a.source, out/'build'); cr.self_test(lib)
    _, merge = mn.parse_merge(nv.MERGE)
    data = {t:{} for t in selected}
    for arm,path,bias in models:
        import torch
        ck = torch.load(path,map_location='cpu',weights_only=False)
        torch,net,head,roles,device = vc.load(a.init,path,8)
        assert hashlib.sha256(Path(path).read_bytes()).hexdigest() == report['checkpoint_hashes'][arm]
        net.modules.eval()
        for track in selected:
            path=Path(a.cache)/(track+'.npy'); start=mn.dev_excerpt(str(path),6*mn.SR)
            s=mn.merge_groups(mn.expand_slots(mn.read_window(str(path),start,6*mn.SR)),merge).astype(np.float32)/32768
            with torch.no_grad():
                f,_,_,_,_=nv.targets(torch,torch.as_tensor(s[None],device=device))
                z,trunk=head.logits(f); z=z[0].cpu().numpy();other=torch.sigmoid(trunk)[0,...,1:].cpu().numpy()
                # Full frozen257-bin trunk, separate from the native vocal row.
                _,_,rear_logits=net.trunk(mn.standardize(torch,f).clamp(-6,6))
                rear_post=torch.sigmoid(rear_logits)
                elig=mn.rear_eligibility(rear_post,roles)
                if getattr(net,'calib',None):
                    elig=torch.sigmoid(net.calib['a']*torch.logit(elig.clamp(1e-4,1-1e-4))+net.calib['b'])
                rear_elig=elig[0].cpu().numpy();rear_prot=(1-elig)[0].cpu().numpy()
            v,o=s[0],s[1:].sum(0); V,O=cp.spectrum(v,len(z)),cp.spectrum(o,len(z))
            vocal_rows=cp.controls(z,other,bias)
            if 'rear_elig' in data[track]:
                assert np.array_equal(data[track]['rear_elig'],rear_elig), 'frozen rear output differs'
                assert np.array_equal(data[track]['rear_prot'],rear_prot), 'frozen protection differs'
            data[track]['rear_elig']=rear_elig.copy();data[track]['rear_prot']=rear_prot.copy()
            data[track][arm+'_vocal_rows']=vocal_rows.copy()
            data[track]['source_voice_full']=v.T.copy();data[track]['source_other_full']=o.T.copy()
            y,wg,_=cr.run(lib,V+O,vocal_rows)
            data[track][arm+'_mixture']=cr.istft(y).astype(np.float32)
            data[track][arm+'_voice']=cr.istft(cr.replay(V,wg)).astype(np.float32)
            data[track][arm+'_other']=cr.istft(cr.replay(O,wg)).astype(np.float32)
            length=len(data[track][arm+'_mixture'])
            data[track]['source_voice']=v[:,:length].T.copy()
            data[track]['source_other']=o[:,:length].T.copy()
            data[track]['source_start']=np.array(start)
        del net,head
    for track,arrays in data.items():
        np.savez_compressed(out/(track+'.npz'),**arrays)
    (out/'manifest.json').write_text(json.dumps(dict(scope=__doc__,tracks=selected,report=str(Path(a.report).resolve()),
        report_sha256=hashlib.sha256(Path(a.report).read_bytes()).hexdigest(),sample_rate=48000,
        selection='all_check' if a.all_check else 'first_six_check',bias=report['bias'],control_bias=report.get('control_bias',0.),
        reference_bias=report.get('reference_bias',0.),models=[k for k,_,_ in models],checkpoint_hashes=report['checkpoint_hashes'], boundary='stereo -> captured C centre only; no full scene',
        source_hashes=json.loads((out/'build/source_hashes.json').read_text())),indent=2)+'\n')
    (out/'DONE').write_text('source-selected isolated-block PCM probes\n')


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    for k in ('source','cache','init','coarse','native','report','out'):p.add_argument('--'+k,required=True)
    p.add_argument('--all-check',action='store_true',help='Export every check song from the fixed calibration partition')
    p.add_argument('--reference',help='Also export the fixed reference checkpoint named in calibration')
    main(p.parse_args())
