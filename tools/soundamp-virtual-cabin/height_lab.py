#!/usr/bin/env python3
"""Paired, offline Height experiment; no vehicle writes or acoustic simulation.

Only the first-B main -> two-tail route differs. Non-Height B is zero in BOTH
arms, so 'retained' is a recovered Height reference, NOT complete stock 3D.
Input mapping and settled controls are explicit hypotheses recorded in report.
The candidate is a coherence/onset heuristic, not a semantic/vocal separator.
"""
import argparse
import hashlib
import json
from pathlib import Path
from functools import lru_cache

import numpy as np
import soundfile as sf
from scipy.signal import lfilter, sosfilt

from amp_b_bound_scenario import retained_config
from amp_b_spectral_binding import load_spectral_calibration, bind_spectral_parameters
from amp_b_tail_binding import bind_effective_tails
from amp_b_transform import forward_real, inverse_real
from amp_b_window import load_spectral_tables
from amp_b_upstream import BInputPathFixedReference
from amp_dsp_chain import AmpChain, SR, ROOT, delay_channels

HOP = 512
HEIGHT = [2, 3, 4, 5]  # config-order outputs; ODIS = index + 1
NAMES = ['retained', 'selective']


@lru_cache(maxsize=1)
def spectral_tables():
    return load_spectral_tables()


def fingerprint(path):
    p = Path(path).resolve()
    return dict(path=str(p), sha256=hashlib.sha256(p.read_bytes()).hexdigest())


def load_setup(input_eq_bank=7):
    base = ROOT / 'assets/soundamp/remaining-blocks-20260920-v3'
    controls = json.loads((base / 'b_config_control.json').read_text())
    modes = json.loads((base / 'b_mode_control.json').read_text())
    cfg = retained_config(controls, source='b01', bank=1)
    order = ['20:default', '16:5']
    pointers = {int(k): v for name in order for k, v in modes['pointer_maps'][name].items()}
    cal = load_spectral_calibration(source='b01')
    spectral = bind_spectral_parameters(cal, effective_config=cfg, pointers=pointers)
    if spectral['main_enabled']:
        raise ValueError('This experiment requires the retained B01 main mask disabled')
    bound = bind_effective_tails(effective_config=cfg, pointers=pointers, library_mode=5,
                               assume_successful_settled_allocations=True, zero_histories=True)
    # Medium baseline values from the retained bank; NOT a full control replay.
    if not np.allclose([cfg[316], cfg[317], cfg[377]], [96, 96, 1.6]):
        raise ValueError('Unexpected retained Height baseline')
    upstream = dict(audit_path=str(base / 'audit.json'),
                    graph_input_sources=[0, 1, 2, 3, 4, 5, None, None],
                    eq_family='tone', shared_gains_tenths_db=[0]*4,
                    bank_index=input_eq_bank, delay_samples=0)
    chain = AmpChain(row=3, upstream_scenario=upstream)
    meta = dict(kind='paired_height_isolation_v1', actual_vehicle_state_proven=False,
                acoustics='none; electrical signal comparison, not sound at the ears',
                calibration='B01 bank1 retained, zero histories, settled parameters',
                controls='retained Medium-like tail values; row3; no complete API replay',
                pointer_order=order, input_mapping_hypothesis=upstream['graph_input_sources'],
                input_eq_bank_hypothesis=input_eq_bank,
                comparison_boundary='same prepared main spectra, same tail and output filters',
                candidate='bounded coherence/balance/onset mask; no semantic model',
                non_height_b='zero in both arms; does not compare complete stock 3D',
                complex_block='identity hypothesis', second_b='zero hypothesis',
                dynamic_output_limiters='not enabled; FLOAT output preserves overloads',
                wrapper_delay_samples=1024, fft_ola_delay_samples=512,
                allpass_parameters=bound['two_tail'], finish_parameters=bound['finish'],
                spectral=cal['metadata'], electronics=chain.metadata(),
                source_files=[fingerprint(base / x) for x in
                              ('b_config_control.json', 'b_mode_control.json', 'audit.json')])
    return chain, bound, spectral['input_mix_gain'], meta


def cascade(x, records):
    """Fast fixed counterpart of LibraryFilterCascade, checked against reference."""
    sos = []
    for i, (b0, b1, b2, fb1, fb2) in enumerate(records):
        if i == len(records)-1 and len(records) % 2 and abs(fb2) < np.float32(1e-5):
            b2 = fb2 = 0.
        sos.append([b0, b1, b2, 1., -fb1, -fb2])
    return sosfilt(np.asarray(sos), x, axis=0) if sos else x.copy()


def allpass(x, p, nested):
    if p is None:
        return x.copy()
    if nested:
        d1, d2 = max(1, p['delay1']), max(1, p['delay2'])
        g1, g2 = p['gain1'], p['gain2']
        b = np.zeros(d1+d2+1); a = b.copy()
        for i, v in [(0,g2), (d1,g1*g2), (d2,g1), (d1+d2,1.)]: b[i] += v
        for i, v in [(0,1.), (d1,g1), (d2,g1*g2), (d1+d2,g2)]: a[i] += v
    else:
        b = np.zeros(p['delay']+1); a = b.copy()
        b[0] = p['gain']; b[-1] = 1.; a[0] = 1.; a[-1] = p['gain']
    return lfilter(b, a, x)


def tail_finish(x, bound):
    p, f = bound['two_tail'], bound['finish']
    y = delay_channels(x, [p['common_delay']+d for d in p['channel_delays']])
    y = cascade(y*p['pre_eq_gain'], p['eq_records'])
    for i in range(2):
        y[:, i] = allpass(allpass(y[:, i], p['nested'][i], True), p['single'][i], False)
    y *= p['final_gain'] * f['two_gain']
    y = cascade(cascade(y, f['two_eq']), f['final_eq']) * f['final_gain']
    return delay_channels(y, [1024, 1024])


def analyse(x):
    """Recovered 1024/512 WOLA layout, retained window/packing tables, host FFT."""
    x = np.asarray(x, float)
    if x.ndim != 2 or x.shape[1] != 2 or not np.isfinite(x).all():
        raise ValueError('finite stereo required')
    tables = spectral_tables()
    window, twiddles = tables['window'], tables['twiddles']
    count = (len(x)+HOP-1)//HOP
    padded = np.pad(x, ((HOP, count*HOP-len(x)), (0,0)))
    z = np.empty((count, 513, 2), complex)
    for k in range(count):
        for c in range(2):
            z[k,:,c] = forward_real(padded[k*HOP:k*HOP+1024,c]*window, twiddles=twiddles)
    return z


def synthesise(z, frames):
    tables = spectral_tables()
    window, twiddles = tables['window'], tables['twiddles']
    y = np.zeros(((len(z)+1)*HOP,2))
    for k, frame in enumerate(z):
        for c in range(2):
            y[k*HOP:k*HOP+1024,c] += inverse_real(frame[:,c], twiddles=twiddles)*window
    return y[:frames]


def selective_mask(z):
    """Mixture-derived controls; freeze this mask for attribution to truth stems.

    Complex coherence rejects coherent off-centre and anti-phase sources too.
    Balance suppresses a one-sided source. Neither cue identifies instruments.
    Onset protection attacks immediately and releases over 80 ms.
    """
    freq = np.fft.rfftfreq(1024, 1/SR)
    band = np.clip((freq-350)/450,0,1)*np.clip((12000-freq)/3000,0,1)
    a = np.exp(-HOP/(SR*.080)); slow_a = np.exp(-HOP/(SR*.150))
    p = np.zeros((513,2)); cross = np.zeros(513,complex)
    slow = np.zeros(513); previous = np.zeros(513); result = []
    for k, frame in enumerate(z):
        instant = np.abs(frame)**2
        p = a*p+(1-a)*instant
        cross = a*cross+(1-a)*frame[:,0]*frame[:,1].conj()
        coherence = np.clip(np.abs(cross)/np.sqrt(p[:,0]*p[:,1]+1e-30),0,1)
        balance = 2*np.sqrt(p[:,0]*p[:,1])/(p.sum(axis=1)+1e-20)
        energy = instant.mean(axis=1)
        if k == 0: slow = energy.copy()
        onset = np.clip(np.sqrt((slow+1e-20)/(energy+1e-20)),0,1)
        slow = slow_a*slow+(1-slow_a)*energy
        target = band*np.sqrt(1-coherence)*balance*onset
        # Smooth frequency to reduce isolated-bin musical noise.
        target = np.convolve(target, [.25,.5,.25], mode='same')
        mask = np.where(target < previous, target, a*previous+(1-a)*target)
        mask[energy < 1e-18] = 0
        result.append(mask); previous = mask
    return np.asarray(result)


def prepare(x6, chain, gain):
    common = BInputPathFixedReference(chain.upstream_parameters, **chain.upstream_args).process(
        x6 @ chain.input_binding.T)
    return common[:,:2] + gain*common[:,2:3]


def run_pair(x6, chain, bound, gain, mask=None):
    prepared = prepare(x6, chain, gain)
    z = analyse(prepared)
    if mask is None: mask = selective_mask(z)
    if mask.shape != z.shape[:2] or not np.isfinite(mask).all() or np.any((mask<0)|(mask>1)):
        raise ValueError('mask must match frames/bins and be bounded [0,1]')
    out, buses = {}, {}
    for name, m in [('retained',np.ones_like(mask)), ('selective',mask)]:
        pair = tail_finish(synthesise(z*m[:,:,None],len(x6)),bound)
        bus = np.zeros((len(x6),10)); bus[:,8:10] = pair
        buses[name] = pair
        out[name] = chain.process(x6, first_b=bus, capture_stages=False)['out']
    return out, buses, mask


def db_rms(x):
    return float(20*np.log10(max(float(np.sqrt(np.mean(np.square(x)))),1e-15)))


def metrics(out, buses, source_frames):
    result = {}
    for name in NAMES:
        y, pair = out[name], buses[name]
        result[name] = dict(height_rms_dbfs=db_rms(y[:,HEIGHT]),
            height_outputs_rms_dbfs={str(i):db_rms(y[:,i]) for i in HEIGHT},
            height_bus_rms_dbfs=db_rms(pair),
            peak_dbfs=float(20*np.log10(max(float(np.max(abs(y))),1e-15))),
            samples_over_0dbfs=int(np.count_nonzero(abs(y)>1)),
            tail_last_100ms_dbfs=db_rms(y[-4800:,HEIGHT]),
            programme_frames=source_frames)
    nonheight = [i for i in range(16) if i not in HEIGHT]
    result['non_height_max_abs_difference'] = float(np.max(abs(out['retained'][:,nonheight]-out['selective'][:,nonheight])))
    result['height_change_db'] = result['selective']['height_rms_dbfs']-result['retained']['height_rms_dbfs']
    return result


def fixtures(seconds=6):
    """Known synthetic stems, not labelled as real vocals or real music."""
    n = round(seconds*SR); t = np.arange(n)/SR; rng = np.random.default_rng(84)
    def mono(v, l=1, r=1): return np.column_stack((l*v,r*v))
    centre = .04*(np.sin(2*np.pi*220*t)+.4*np.sin(2*np.pi*880*t))*(.6+.4*np.sin(2*np.pi*2*t)**2)
    pan = .035*np.sin(2*np.pi*1170*t)*(np.sin(2*np.pi*.6*t)**2)
    diffuse = lfilter([1,-.7],[1,-.2],rng.normal(size=(n,2)),axis=0)*.018
    # Fade-in avoids treating the entire test as an onset.
    diffuse *= np.minimum(t/.5,1)[:,None]
    attacks = np.zeros((n,2))
    for at in np.arange(.7,seconds-.1,.6):
        start = round(at*SR); count = min(2400,n-start)
        attacks[start:start+count] += .09*rng.normal(size=(count,2))*np.exp(-np.arange(count)/400)[:,None]
    return {'coherent_centre':mono(centre), 'hard_left_lead':mono(pan,1,0),
            'diffuse_noise':diffuse, 'independent_attacks':attacks,
            'antiphase_ambience':mono(.02*np.sin(2*np.pi*1750*t),1,-1)}


def six(x):
    if x.shape[1] == 6: return x
    if x.shape[1] != 2: raise ValueError('stereo or PCM6 required')
    return np.pad(x,((0,0),(0,4)))


def write_audio(folder, out, buses, original, report):
    # One COMMON attenuation for both Height previews, preserving differences.
    peak = max(float(np.max(abs(b))) for b in buses.values())
    scale = min(1.,.7/max(peak,1e-20))
    report['preview'] = dict(kind='isolated Height bus stereo, NOT binaural/cabin',
                            common_gain_db=float(20*np.log10(scale)), independent_normalization=False)
    sf.write(folder/'input.wav',original,SR,subtype='FLOAT')
    for name in NAMES:
        sf.write(folder/f'{name}-outputs16.wav',out[name],SR,subtype='FLOAT')
        sf.write(folder/f'{name}-height.wav',buses[name]*scale,SR,subtype='PCM_24')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--input',type=Path,required=True)
    p.add_argument('--out',type=Path,required=True)
    p.add_argument('--seconds',type=float,default=12)
    p.add_argument('--input-eq-bank',type=int,choices=range(16),default=7)
    a = p.parse_args()
    if a.out.exists(): raise ValueError('Use a new output directory')
    if not np.isfinite(a.seconds) or a.seconds <= 0: raise ValueError('positive seconds required')
    x, rate = sf.read(a.input,frames=round(a.seconds*SR),always_2d=True)
    if rate != SR or x.shape[1] not in (2,6) or not len(x) or not np.isfinite(x).all():
        raise ValueError('finite 48k stereo/PCM6 input required; no implicit resampling')
    a.out.mkdir(parents=True)
    chain,bound,gain,meta = load_setup(a.input_eq_bank)
    meta.update(input=fingerprint(a.input),input_channels=x.shape[1],
                bed='stereo placed in L/R of PCM6; C/LFE/Ls/Rs zero, NOT a SCENE render' if x.shape[1]==2 else 'supplied PCM6',
                code=[fingerprint(Path(__file__)),fingerprint(Path(__file__).with_name('amp_dsp_chain.py'))],
                fft='recovered real-FFT equations/window/packing tables, host complex FFT, not bit-exact',
                tail_padding_seconds=1, truncation='first requested seconds; exact used frames reported')
    print('Rendering retained/selective music...',flush=True)
    padded = np.pad(six(x),((0,SR),(0,0)))
    out,buses,mask = run_pair(padded,chain,bound,gain)
    report = dict(setup=meta,music=metrics(out,buses,len(x)))
    write_audio(a.out,out,buses,x,report)
    np.savez_compressed(a.out/'music-mask.npz',mask=mask)
    print('Rendering known-stem probe and frozen-mask attribution...',flush=True)
    stems = fixtures(); mix = sum(stems.values())
    y = np.pad(six(mix),((0,SR),(0,0)))
    po,pb,pm = run_pair(y,chain,bound,gain)
    probe = a.out/'probe';probe.mkdir()
    report['probe'] = metrics(po,pb,len(mix))
    write_audio(probe,po,pb,mix,report['probe'])
    report['attribution'] = {}
    reconstructed = {name:np.zeros_like(pb[name]) for name in NAMES}
    for name,stem in stems.items():
        so,sb,_ = run_pair(np.pad(six(stem),((0,SR),(0,0))),chain,bound,gain,mask=pm)
        report['attribution'][name] = metrics(so,sb,len(stem))
        for branch in NAMES: reconstructed[branch] += sb[branch]
    report['frozen_mask_sum_error'] = {name:float(np.max(abs(reconstructed[name]-pb[name]))) for name in NAMES}
    report['limits'] = ['No measured cabin transfer or subjective superiority claim.',
        'Coherence is not a vocal detector: diffuse vocals and sustained wide drums can leak.',
        'Hard-panned/mono/antiphase ambience can be rejected even when musically desirable.',
        'Lower Height level by itself is not proof of better clarity.',
        'No production SCENE integration or hardware patch; isolated Height experiment.',
        'One retained track and synthetic probe are development evidence, not a listening benchmark.']
    (a.out/'report.json').write_text(json.dumps(report,indent=2,allow_nan=False))
    write_page(a.out,report)
    print(json.dumps({'music':report['music'],'attribution_db':{k:v['height_change_db'] for k,v in report['attribution'].items()},'out':str(a.out)},indent=2),flush=True)


def write_page(folder,report):
    rows = ''.join(f'<tr><td>{k}</td><td>{v["height_change_db"]:.1f} dB</td></tr>' for k,v in report['attribution'].items())
    text = '''<!doctype html><html lang="ru"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>Height — сравнение сигналов</title><style>body{font:17px/1.6 system-ui;background:#f5f5f2;color:#223331;max-width:850px;margin:40px auto;padding:0 22px}h1{font-size:32px}section{background:white;border:1px solid #d4ded8;border-radius:12px;padding:20px;margin:20px 0}audio{width:100%}button{padding:12px;margin:5px;border:1px solid #78918a;background:#edf1ee;border-radius:7px;cursor:pointer}table{width:100%;border-collapse:collapse}td,th{text-align:left;border-bottom:1px solid #ddd;padding:9px}small{color:#4f625d}a{color:#245e55}</style><h1>Штатный Height / выборочный Height</h1><p>Сравнение электрических сигналов в Virtual Cabin. Это не акустическая модель салона: в наушниках можно оценить содержимое Height, но не его положение над головой.</p><section><h2>Музыкальный фрагмент</h2><p>Из прежнего album01.wav. Основной тракт одинаковый; меняется только формирование Height. Остальные B-ветви отключены в обоих сценариях: это не сравнение со всем штатным 3D.</p><audio id="player" controls src="retained-height.wav"></audio><button data-file="retained-height.wav">A · штатная Height-ветвь</button><button data-file="selective-height.wav">B · выборочная Height-ветвь</button><p id="current">A · штатная Height-ветвь</p><small>Одинаковое усиление, без раздельной нормализации. B может быть тише: это не доказательство улучшения.</small><p><a href="input.wav">Исходный фрагмент</a> · <a href="retained-outputs16.wav">A: 16 выходов FLOAT</a> · <a href="selective-outputs16.wav">B: 16 выходов FLOAT</a></p></section><section><h2>Что изменено</h2><p>Вариант B ослабляет согласованный сигнал, односторонние источники и атаки. Устойчивые несогласованные составляющие проходят сильнее. Детектор использует только входную смесь; отдельные тестовые составляющие доступны лишь для проверки. Семантического распознавания вокала здесь нет.</p><p>В обоих вариантах одинаковые штатные Height-EQ, all-pass, задержки и дальнейшие выходные фильтры. Конфигурация B01 bank 1, сохранённые параметры около Medium; входной EQ bank 7 — гипотеза, не считанное состояние машины.</p></section><section><h2>Контрольный сигнал</h2><audio controls src="probe/retained-height.wav"></audio><p>A · штатная Height-ветвь</p><audio controls src="probe/selective-height.wav"></audio><p>B · выборочная Height-ветвь</p><table><tr><th>Известная составляющая</th><th>Изменение энергии на Height-выходах</th></tr>ROWS</table><small>Одна маска вычислена по полной смеси, затем заморожена для всех составляющих. Синтетический центр — не запись вокала. Отклонение antiphase ambience показывает ограничение алгоритма.</small></section><p>Не-Height выходы совпадают: ERROR. <a href="report.json">Параметры, метрики и ограничения</a>.</p><script>const p=document.querySelector('#player');let request=0;document.querySelectorAll('[data-file]').forEach(b=>b.onclick=()=>{const n=++request,t=p.currentTime,playing=!p.paused;p.pause();p.src=b.dataset.file;p.onloadedmetadata=()=>{if(n!==request)return;p.currentTime=Math.min(t,p.duration);if(playing)p.play().catch(()=>{});};p.load();document.querySelector('#current').textContent=b.textContent;});</script></html>'''
    text=text.replace('ROWS',rows).replace('ERROR',str(report['music']['non_height_max_abs_difference']))
    (folder/'index.html').write_text(text)


if __name__ == '__main__': main()
