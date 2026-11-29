#!/usr/bin/env python3
"""Check frozen centre-block readout on extra same-song and frozen-wall windows.

No fitting on these windows. Same subsystem boundary/limits as centre_pair.
Extra excerpts reuse development songs; frozen probes are diagnostic fixtures.
"""
import argparse
import json
from pathlib import Path
import numpy as np
import mask_net as mn
import native_vocal as nv
import vocal_checkpoint as vc
import centre_pair as cp
import centre_replay as cr
from native_pair_report import finite


def main(a):
    out=Path(a.out);out.mkdir(parents=True,exist_ok=False)
    report=json.loads(Path(a.report).read_text())
    models=[('N0',a.coarse),('N1',a.native)]+([('R',a.reference)] if a.reference else [])
    vc.verify_calibration(report,a.init,dict(models))
    lib=cr.build(a.source,out/'build');cr.self_test(lib)
    heads={}
    for arm,path in models:
        import torch
        ck=torch.load(path,map_location='cpu',weights_only=False)
        torch,net,head,roles,device=vc.load(a.init,path,8)
        net.modules.eval();heads[arm]=head
    assert roles.names==['vocals','drum_core','bass','other']
    _,merge=mn.parse_merge(nv.MERGE);rows=[]
    def run(tag,track,start,stems):
        with torch.no_grad():
            f,_,_,_,_=nv.targets(torch,torch.as_tensor(stems[None],device=device))
            item=dict(heads={})
            for arm,head in heads.items():
                z,t=head.logits(f);item['heads'][arm]=z[0].cpu().numpy(),torch.sigmoid(t)[0,...,1:].cpu().numpy()
        v,o=stems[0],stems[1:].sum(0)
        V,O=cp.spectrum(v,f.shape[1]),cp.spectrum(o,f.shape[1])
        item.update(v=V,o=O,mix=V+O,vpcm=v.T,vden=cp.energy(v.T),oden=cp.energy(o.T))
        row=dict(tag=tag,track=track,start=start,partition='fit_songs' if track in report['fit_tracks'] else 'check_songs',
                 coarse=cp.evaluate(lib,item,'N0',report.get('control_bias',0.),detailed=True),native=cp.evaluate(lib,item,'N1',report['bias'],detailed=True))
        if a.reference:
            row['reference']=cp.evaluate(lib,item,'R',report.get('reference_bias',0.),detailed=True)
        rows.append(row)
    n=6*mn.SR
    for track in sorted(report['fit_tracks']+report['check_tracks']):
        path=Path(a.cache)/(track+'.npy');N=mn.npy_header(str(path))[0][2];assert N>=n
        for start in (N//10,N//3,2*N//3):
            start=min(int(start),N-n)
            stems=mn.merge_groups(mn.expand_slots(mn.read_window(str(path),start,n)),merge).astype(np.float32)/32768
            run('extra',track,start,stems)
    print('extra complete',len(rows),flush=True)
    for group,batch in enumerate(torch.load(a.rock_dev,map_location='cpu',weights_only=False)):
        for i,stems in enumerate(batch):
            run('frozen:'+str(group),'frozen:'+str(group)+':'+str(i),0,stems.cpu().numpy())
    (out/'rows.json').write_text(json.dumps(finite(rows),indent=2,allow_nan=False)+'\n')
    summary=dict(scope=__doc__,bias=report['bias'],reference_report=str(Path(a.report).resolve()),groups={})
    for group in sorted({r['tag'] for r in rows}):
        rr=[r for r in rows if r['tag']==group]
        summary['groups'][group]={key:{arm:float(np.mean([r[arm][key] for r in rr if r[arm][key] is not None])) if any(r[arm][key] is not None for r in rr) else None for arm in (('coarse','native','reference') if a.reference else ('coarse','native'))} for key in ('voice','instrument','centre_voice_energy','centre_instrument_energy','gate_open_fraction')}
    (out/'summary.json').write_text(json.dumps(finite(summary),indent=2,allow_nan=False)+'\n')
    (out/'DONE').write_text('additional fixed-window subsystem checks complete\n')
    print(json.dumps(finite(summary),indent=2,allow_nan=False),flush=True)


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    for k in ('source','cache','init','coarse','native','report','rock-dev','out'):p.add_argument('--'+k,required=True)
    p.add_argument('--reference')
    main(p.parse_args())
