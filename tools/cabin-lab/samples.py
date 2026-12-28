"""Generate reproducible, quiet, discrete PCM stimuli for the local cabin kit."""
import json
import struct
import sys
import uuid
import wave
from pathlib import Path

import numpy as np

RATE = 48000
LABELS = ['L','R','C','LFE','Ls','Rs','TFL','TFR']
# WAVEFORMATEXTENSIBLE bit order per Microsoft's mmreg.h.
BITS = [0x1,0x2,0x4,0x8,0x200,0x400,0x1000,0x4000]
LEVEL = 10 ** (-24/20)


def signal(lo, hi, duration):
    t = np.arange(round(duration*RATE))/RATE
    k = np.log(hi/lo)/duration
    ramp = np.minimum(1, np.minimum(t, duration-t)/.012)
    return LEVEL*np.sin(2*np.pi*lo/k*np.expm1(t*k))*np.sin(ramp*np.pi/2)**2


def save(path, x):
    n = x.shape[1]
    raw = np.rint(np.clip(x,-1,1)*32767).astype('<i2').tobytes()
    fmt = struct.pack('<HHIIHHHHI', 0xfffe,n,RATE,RATE*2*n,2*n,16,22,16,sum(BITS[:n]))
    fmt += uuid.UUID('00000001-0000-0010-8000-00aa00389b71').bytes_le
    chunk = b'WAVEfmt '+struct.pack('<I',len(fmt))+fmt+b'data'+struct.pack('<I',len(raw))+raw
    path.write_bytes(b'RIFF'+struct.pack('<I',len(chunk))+chunk)


def generate(folder, voice):
    with wave.open(str(voice)) as f:
        assert (f.getframerate(),f.getnchannels(),f.getsampwidth())==(RATE,1,2)
        y = np.frombuffer(f.readframes(f.getnframes()),dtype='<i2').astype(float)
    assert np.max(abs(y)) > 0 and len(y) < 3*RATE
    y *= LEVEL/np.max(abs(y))
    rng = np.random.default_rng(2026)
    freqs = np.fft.rfftfreq(RATE,1/RATE)
    noise = np.fft.irfft(np.exp(2j*np.pi*rng.random(len(freqs))) /
                         np.sqrt(np.maximum(1,freqs))*((freqs>=200)&(freqs<9000)))
    noise *= np.sin(np.minimum(1,np.minimum(np.arange(RATE),np.arange(RATE)[::-1])/(RATE*.025))*np.pi/2)**2
    noise *= LEVEL/np.max(abs(noise))
    folder.mkdir(parents=True,exist_ok=True)
    info = {}
    for n, name in [(2,'2.0'),(6,'5.1'),(8,'5.1.2')]:
        blocks, parts = [], []
        def emit(x, channels, label, **meta):
            p = np.zeros((len(x),n))
            p[:,channels] = x[:,None]/np.sqrt(len(channels))
            parts.append(dict(start=sum(map(len,blocks)),length=len(x),tag=label,channels=channels,**meta))
            blocks.extend([p,np.zeros((round(.45*RATE),n))])
        blocks.append(np.zeros((round(1.5*RATE),n)))
        emit(signal(1800,8400,.18),[0],'start')
        for ch in range(n):
            lo,hi = (30,120) if ch==3 else (180,18000) if ch>=6 else (50,18000)
            emit(signal(lo,hi,1.2),[ch],'sweep',lo=lo,hi=hi)
        for ch in ([0,1,2] if n>2 else [0,1]):
            emit(noise,[ch],'pink')
        for channels in ([[0],[1],[2],[0,1],[0,1,2]] if n>2 else [[0],[1],[0,1]]):
            emit(y,channels,'voice')
        emit(signal(8400,1800,.18),[0],'end')
        blocks.append(np.zeros((RATE,n)))
        x = np.concatenate(blocks)
        save(folder/('Cabin-'+name+'.wav'),x)
        info[str(n)] = dict(name=name,rate=RATE,frames=len(x),channels=LABELS[:n],parts=parts)
        print(name, len(x)/RATE, 's', np.max(abs(x)))
    (folder/'signals.json').write_text(json.dumps(info,indent=2)+'\n')


if __name__=='__main__':
    generate(Path(sys.argv[1]),Path(sys.argv[2]))
