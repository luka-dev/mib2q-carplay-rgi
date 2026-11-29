#!/usr/bin/env python3
"""Build listening/plot artifacts from height_lab outputs; no rerender or DSP changes."""
import argparse
import json
from pathlib import Path
import numpy as np
import soundfile as sf
from scipy.signal import welch
import matplotlib
matplotlib.use('Agg')
import matplotlib.pyplot as plt
from height_lab import fingerprint, write_page


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('run',type=Path)
    a=p.parse_args(); root=a.run
    report=json.loads((root/'report.json').read_text())
    x,sr=sf.read(root/'retained-height.wav',always_2d=True)
    y,rate=sf.read(root/'selective-height.wav',always_2d=True)
    if rate!=sr or x.shape!=y.shape or not np.isfinite([x,y]).all():
        raise ValueError('matching finite Height previews required')
    rms=lambda v:float(np.sqrt(np.mean(v*v)))
    if min(rms(x),rms(y))<1e-12: raise ValueError('cannot match silent previews')
    gain=rms(x)/rms(y)
    attenuation=min(1.,.7/max(float(np.max(abs(x))),float(np.max(abs(y*gain)))))
    sf.write(root/'retained-rms-match.wav',x*attenuation,sr,subtype='PCM_24')
    sf.write(root/'selective-rms-match.wav',y*gain*attenuation,sr,subtype='PCM_24')
    review=dict(kind='secondary RMS-matched diagnostic; not LUFS or perceived-loudness matching',
                selective_gain_db=float(20*np.log10(gain)),
                common_attenuation_db=float(20*np.log10(attenuation)),
                source=[fingerprint(root/'retained-height.wav'),fingerprint(root/'selective-height.wav')],
                source_code=fingerprint(__file__),raw_files_unchanged=True)
    (root/'review.json').write_text(json.dumps(review,indent=2))
    plt.rcParams.update({'font.size':10,'axes.spines.top':False,'axes.spines.right':False})
    fig,axes=plt.subplots(2,1,figsize=(10,7),layout='constrained')
    colors=['#56776e','#b77642']
    for z,label,color in [(x,'Retained Height',colors[0]),(y,'Selective Height',colors[1])]:
        f,power=welch(z,fs=sr,nperseg=4096,axis=0)
        axes[0].semilogx(f[1:],10*np.log10(np.maximum(power.mean(axis=1)[1:],1e-20)),label=label,color=color)
        block=2400; n=len(z)//block
        energy=np.sqrt(np.mean(z[:n*block].reshape(n,block,2)**2,axis=(1,2)))
        axes[1].plot((np.arange(n)+.5)*block/sr,20*np.log10(np.maximum(energy,1e-12)),label=label,color=color)
    axes[0].set(xlim=(100,20000),ylim=(-130,-30),xlabel='Frequency (Hz)',ylabel='PSD (dBFS / Hz)',
                title='Height bus spectra — same gain, electrical signals')
    axes[0].legend(); axes[0].grid(alpha=.2)
    axes[1].set(xlabel='Time (seconds)',ylabel='50 ms RMS (dBFS)',ylim=(-100,0),
                title='Level over time — lower level is not proof of better sound')
    axes[1].grid(alpha=.2)
    fig.savefig(root/'height-signals.png',dpi=150);plt.close(fig)
    write_page(root,report)
    page=(root/'index.html').read_text()
    page=page.replace('Из прежнего album01.wav.', 'Из прежнего album01.wav: 12 секунд музыки и 1 секунда хвоста. Стерео подано в L/R, остальные входы нулевые; SCENE 5.1 здесь не используется.')
    extra=f'''<section><h2>Проверка без преимущества по общему уровню</h2><p>Дополнительная пара с одинаковым средним RMS. Выборочный вариант усилен на {review['selective_gain_db']:.1f} dB; затем к обоим применено общее ослабление {review['common_attenuation_db']:.1f} dB. Это сравнение характера сигнала, не рекомендуемая настройка Height и не точное выравнивание воспринимаемой громкости.</p><button data-file="retained-rms-match.wav">A · RMS-сравнение</button><button data-file="selective-rms-match.wav">B · RMS-сравнение</button><p>Кнопки переключают основной плеер, сохраняя время.</p><img src="height-signals.png" style="width:100%;height:auto" alt="Спектр и RMS Height-сигналов при общем усилении"><p><a href="review.json">Параметры RMS-сравнения</a></p></section>'''
    page=page.replace('<section><h2>Контрольный сигнал',extra+'<section><h2>Контрольный сигнал')
    # Blob URLs support seeking even when the preview server lacks HTTP Range.
    script='''<script>
const p=document.querySelector('#player'),cache=new Map();let request=0;
async function switchFile(file,label){
 const n=++request,t=p.currentTime,playing=!p.paused;p.pause();
 try {
  if(!cache.has(file))cache.set(file,fetch(file).then(r=>{if(!r.ok)throw Error(r.status);return r.blob();}).then(URL.createObjectURL));
  const url=await cache.get(file);if(n!==request)return;
  p.onloadedmetadata=()=>{if(n!==request)return;p.currentTime=Math.min(t,p.duration);if(playing)p.play().catch(()=>{});};
  p.src=url;p.dataset.file=file;p.load();document.querySelector('#current').textContent=label;
 }catch(e){cache.delete(file);document.querySelector('#current').textContent='Не удалось загрузить аудио: '+e.message;}
}
document.querySelectorAll('[data-file]').forEach(b=>b.onclick=()=>switchFile(b.dataset.file,b.textContent));
switchFile('retained-height.wav','A · штатная Height-ветвь');
</script>'''
    page=page[:page.index('<script>')]+script+'</html>'
    (root/'index.html').write_text(page)
    print(json.dumps(review,indent=2))


if __name__=='__main__': main()
