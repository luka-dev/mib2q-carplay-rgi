#!/usr/bin/env python3
"""True-source upmix probes through conditional J525 A-path electronics.

Circuit mean-square sums are not watts, SPL, or pressure summed at an ear.
Source contributions have coherent cross terms: their powers must NOT be
added as if independent. The exact upstream boundary is in probe_manifest;
no live amp, 3D processor or cabin is supplied. These are diagnostics, not a
listening verdict.
"""
import argparse
import hashlib
import json
from pathlib import Path
import numpy as np
from scipy.signal import butter, sosfilt
from speaker_attack_audit import AmpChain, BANDS, deltas

ANALYSIS_SOURCES={p.name:hashlib.sha256(p.read_bytes()).hexdigest() for p in
                  (Path(__file__),Path(__file__).with_name('speaker_attack_audit.py'))}


def six(x):
    y=np.zeros((len(x),6));y[:,:x.shape[1]]=x
    return y


def measure(x, delay):
    result={}
    for band,(lo,hi,groups) in BANDS.items():
        filtered=sosfilt(butter(2,(lo,hi),fs=48000,btype='bandpass',output='sos'),x,axis=0)
        result[band]={}
        for zone,ids in {**groups,**({'front_zone':groups['front']+groups['centre']} if 'centre' in groups else {})}.items():
            # Full probe has one second of source/filters before this window.
            values=[]
            for start,stop in [(1.,5.)]+[(1+.1*i,1+.1*(i+1)) for i in range(40)]:
                sl=slice(round(start*48000)+delay,round(stop*48000)+delay)
                assert sl.stop<=len(x)
                values.append(float(np.mean(np.sum(filtered[sl][:,ids]**2,axis=1))))
            result[band][zone]=values
    return result


def waveform_error(candidate, reference, delay=0, windows=None):
    """Unscaled per-channel vocal error against an unheard fixed reference.

    Preserves gain and phase differences; this is an engineering distance, not
    ear pressure or perceptual quality. The common delay is shared by channels.
    """
    candidate=np.asarray(candidate,dtype=np.float64);reference=np.asarray(reference,dtype=np.float64)
    if candidate.shape!=reference.shape or reference.ndim!=2 or not np.isfinite(candidate).all() or not np.isfinite(reference).all():
        raise ValueError('Finite equal frames x channels signals required')
    if windows is None:windows=[(1.,5.)]+[(1+.1*i,1+.1*(i+1)) for i in range(40)]
    result=[]
    for start,stop in windows:
        lo,hi=round(start*48000)+delay,round(stop*48000)+delay
        if not 0<=lo<hi<=len(reference):raise ValueError('Incomplete common-delay waveform window')
        c,r=candidate[lo:hi],reference[lo:hi]
        rp=np.mean(r*r,axis=0);cp=np.mean(c*c,axis=0);err=np.mean((c-r)**2,axis=0);cross=np.mean(c*r,axis=0)
        valid=rp>=1e-12  # Reporting floor only; never an audibility threshold.
        result.append(dict(reference_mean_square=rp.tolist(),candidate_mean_square=cp.tolist(),error_mean_square=err.tolist(),
                           normalized_error=[float(err[i]/rp[i]) if valid[i] else None for i in range(len(rp))],
                           projection_gain=[float(cross[i]/rp[i]) if valid[i] else None for i in range(len(rp))]))
    return result


def main(a):
    directory,out=Path(a.directory),Path(a.out)
    out.mkdir(parents=True,exist_ok=False)
    manifest=json.loads((directory/'manifest.json').read_text())
    chain=AmpChain(); delay=int(chain.total_a_delay[0])
    assert chain.runtime is None and chain.complex_scenario is None and chain.first_b_scenario is None and chain.second_b_scenario is None
    rows=[]
    for track in manifest['tracks']:
        z=np.load(directory/(track+'.npz')); measurements={};linearity={};cross={};vocal_outputs={};vocal_inputs={}
        arms=('N0','N1','R') if 'R_mixture' in z.files else ('N0','N1')
        for arm in arms:
            outputs={kind:chain.process(six(z[arm+'_'+kind]),capture_stages=False)['out'] for kind in ('mixture','voice','other')}
            vocal_outputs[arm]=outputs['voice'];vocal_inputs[arm]=six(z[arm+'_voice'])
            residual=outputs['mixture']-outputs['voice']-outputs['other']
            linearity[arm]=dict(relative_rms=float(np.sqrt(np.sum(residual**2)/(np.sum(outputs['mixture']**2)+1e-30))),max_abs=float(np.max(abs(residual))))
            for kind,data in outputs.items():measurements[arm+'_'+kind]=measure(data,delay)
            cross[arm]={band:{group:[m-v-o for m,v,o in zip(values,measurements[arm+'_voice'][band][group],measurements[arm+'_other'][band][group])]
                             for group,values in groups.items()} for band,groups in measurements[arm+'_mixture'].items()}
        measurements['source_voice_stereo']=measure(chain.process(six(z['source_voice']),capture_stages=False)['out'],delay)
        measurements['source_other_stereo']=measure(chain.process(six(z['source_other']),capture_stages=False)['out'],delay)
        rows.append(dict(track=track,values=measurements,source_superposition=linearity,coherent_cross_mean_squares=cross,
                         native_vs_coarse={kind:deltas(measurements['N1_'+kind],measurements['N0_'+kind]) for kind in ('mixture','voice','other')},
                         arm_vs_reference=({arm:{kind:deltas(measurements[arm+'_'+kind],measurements['R_'+kind]) for kind in ('mixture','voice','other')} for arm in ('N0','N1')} if 'R' in arms else None),
                         vocal_waveform_error=({arm:dict(pcm6=waveform_error(vocal_inputs[arm],vocal_inputs['R']),
                                                        amp_circuits=waveform_error(vocal_outputs[arm],vocal_outputs['R'],delay)) for arm in ('N0','N1')} if 'R' in arms else None)))
    report=dict(scope=__doc__,source_hashes=ANALYSIS_SOURCES,probe_manifest=manifest,electronic_model=chain.metadata(),sample_rate=48000,
                common_delay_samples=delay,windows_seconds=[[1,5]]+[[1+.1*i,1+.1*(i+1)] for i in range(40)],
                notes=['All100ms windows, not selected vocal phrases.','Six source-selected check songs, no statistical population claim.',
                       'Delay-aligned to front-mid0 for every circuit; inter-circuit electronic delays retained.'], rows=rows)
    (out/'report.json').write_text(json.dumps(report,indent=2,allow_nan=False)+'\n')
    (out/'DONE').write_text('conditional electronic diagnostics, no perceptual acceptance\n')
    print(json.dumps({r['track']:{kind:r['native_vs_coarse'][kind]['body_300_3000']['front_zone'][0] for kind in ('voice','other')} for r in rows},indent=2))


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('directory');p.add_argument('--out',required=True);main(p.parse_args())
