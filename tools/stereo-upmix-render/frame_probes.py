#!/usr/bin/env python3
"""True-source PCM probes from the conditional full SCENE FRAME operator.

Uses presets extracted from initialized production vehicle C (normal/intense),
original frozen257-bin rear rows and separately injected native vocal rows.
Includes upstream frame transfers/anchor/bleed; excludes streaming cold-prefix
parity, outer dynamics/rear-floor/LFE/guard/trim updates and real amp/cabin.
Same-source paired comparisons are diagnostics, not a production sound verdict.
"""
import argparse
import json
from pathlib import Path
import numpy as np
import frame_replay as fr
import centre_pair as cp
import centre_replay as cr


def pcm(source, transferred):
    front=source-transferred[:,:2]
    z=np.stack((front[:,0],front[:,1],transferred[:,4],np.zeros_like(front[:,0]),transferred[:,2],transferred[:,3]),axis=1)
    return cr.istft(z).astype(np.float32)


def main(a):
    directory,out=Path(a.directory),Path(a.out);out.mkdir(parents=True,exist_ok=False)
    original=json.loads((directory/'manifest.json').read_text())
    presets=json.loads(Path(a.presets).read_text());lib=fr.build(out=out/'build')
    for mode,preset in presets['levels'].items():
        # The current source presets have no frame-to-stream rear/bleed delay.
        # Refuse to silently omit one if source presets change in the future.
        assert preset['config']['rear_delay_ms']==0 and preset['config']['bleed_cancel_offset_ms']==0
        target=out/mode;target.mkdir();checks={}
        for track in original['tracks']:
            z=np.load(directory/(track+'.npz'));data={};checks[track]={}
            n=len(z['N0_vocal_rows']);V=cp.spectrum(z['source_voice_full'].T,n);O=cp.spectrum(z['source_other_full'].T,n)
            arms=('N0','N1','R') if 'R_vocal_rows' in z.files else ('N0','N1')
            if ('R' in original.get('models',[])) != ('R' in arms):
                raise ValueError('Reference model missing from probe data')
            for arm in arms:
                cfg=fr.default_config(lib,**preset['config']);opts=fr.default_opts(lib,**preset['options'])
                with fr.FrameReplaySession(lib,cfg=cfg,opts=opts,tx_top=np.asarray(preset['tx_top'],np.float32)) as session:
                    r=session.step(V,O,z['rear_elig'],z['rear_prot'],z[arm+'_vocal_rows'])
                assert r.checks['finite'], (track,arm)
                # Numeric stop only: about100x the forced-branch test floor,
                # not a threshold for audibility or acceptable source changes.
                assert r.checks['rel_err_sources'] < 2e-5, (track,arm,r.checks)
                assert r.checks['front_rel_sources'] < 2e-5, (track,arm,r.checks)
                data[arm+'_mixture']=pcm(V+O,r.mix_out);data[arm+'_voice']=pcm(V,r.v_out);data[arm+'_other']=pcm(O,r.o_out)
                residual=data[arm+'_mixture'].astype(float)-data[arm+'_voice']-data[arm+'_other']
                checks[track][arm]=dict(frame=r.checks,pcm_relative_rms=float(np.sqrt(np.sum(residual**2)/(np.sum(data[arm+'_mixture'].astype(float)**2)+1e-30))),
                    gate_open_fraction=float(np.mean(r.diag['gate_g_used']>.99)),anchor_min=np.min(r.diag['anchor_used'],axis=0).tolist(),
                    mixture_peak_by_channel=np.max(abs(data[arm+'_mixture']),axis=0).tolist())
            length=len(data['N0_mixture']);data['source_voice']=z['source_voice_full'][:length];data['source_other']=z['source_other_full'][:length]
            np.savez_compressed(target/(track+'.npz'),**data)
        manifest=dict(scope=__doc__,boundary='actual SCENE frame operator + OLA, extracted '+mode+' source preset; no outer time-domain controls/LFE/liveamp/cabin',
            mode=mode,models=list(arms),tracks=original['tracks'],sample_rate=48000,bias=original['bias'],original_probe_manifest=original,preset_source_hashes=presets['source_hashes'])
        (target/'manifest.json').write_text(json.dumps(manifest,indent=2,allow_nan=False)+'\n')
        (target/'checks.json').write_text(json.dumps(checks,indent=2,allow_nan=False)+'\n')
        (target/'DONE').write_text('conditional frame source probes complete, not full stream\n')
    (out/'DONE').write_text('source-selected frame probes, normal/intense source presets\n')


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('directory');p.add_argument('--presets',required=True);p.add_argument('--out',required=True);main(p.parse_args())
