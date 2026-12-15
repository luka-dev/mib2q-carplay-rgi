#!/usr/bin/env python3
"""Does the upmix leave any song worse than OFF?  A table over a folder of songs.

    python3 tools/stereo-upmix-render/upmix_corpus_audit.py RENDERER CORPUS_DIR [--levels normal,intense]

RENDERER is a build of scene_render_hook.c (scripts/upmix_level_diff.sh leaves one in
build/upmix_level_diff/render_tree).  CORPUS_DIR holds 48 kHz / 16-bit stereo WAVs.

Every song is rendered with the car's calibration at two input levels: as mastered ("loud") and
turned down to -16 dBFS RMS when it is hotter than that ("norm", about what a streaming app's
loudness normalisation leaves).  Each of those is also rendered 18 dB lower and scaled back, which is
the scene before the cabin guard and the rear trim act (the engine is level-invariant), so their
effect is measured apart from the scene's.

PCM columns, all in dB against the song itself unless said otherwise:
  mid           the front stage (L, R and C) in 250-3000 Hz; midLR is L/R alone, shown, not judged
                (a lead vocal that moved to C is still in front)
  top           front L/R in 6-16 kHz: the top the driver hears from the front tweeters
  all           L+R+C+Ls+Rs in 300-6000 Hz: is the music still there, wherever it plays
  r-f           rear minus front bus (L,R,C) in 300-4000 Hz: the size of the scene
  r-f 2-6k      rear minus front bus (L,R,C) in 2000-6000 Hz: upper-mid/presence scene
  duckF p5      what the guard takes from the front in its worst 5 % of 50 ms blocks
  duckR         what guard and trim take from the rear on average
A line is flagged when it breaks an invariant (limits() below).  Exit status 1 if any line is flagged.

At the speakers: the same ON and OFF renders are also pushed through the amplifier's static A path
(amp_at_speakers.py: profile 0 / bank 1, B = 0, C4D17 identity; the 3D pair circuits are unfed in
that hypothesis) and judged per band at the 16 output circuits, grouped by driver group and
counting only drivers that can play the band (front = door mid/treble + door woofer; centre =
mid + tweeter; rear = doors + C-pillar effect; sub; total = all able drivers).  Values are dB of
electrical band energy against the same song rendered OFF (stereo on L/R only) through the same
chain, so a negative number is the upmix giving that band away at the speakers.  Gated invariants
in limits(): front per band >= -3.0 dB (normal) / -5.5 dB (intense, same anchor as the PCM mid
column), zone per band at the same anchor - the front stage as the listener gets it: front and
centre circuits together, so a lead vocal that moved to C is judged where it now plays instead of
reading as a front loss (the amplifier derives its centre bus from L + R at -8 dB plus C at -3 dB,
so a moved voice keeps its front-stage drive), total per band >= -3.0 dB (a band going quiet for
every able driver at once is a range disappearing; centre/rear/sub are report-only, the upmix is
allowed to move energy there).  Bands where OFF has less than OFF_FLOOR of energy are reported but
cannot flag.

Report-only, per song and level: `cshare` - the render's C channel's share of the input's mid
((L+R)/2) per band, in dB.  The C channel is exactly what centre_vocal() moved (g * M, g =
sqrt(2 w (2 - w)) <= sqrt(2)), the input mid is M plus every wide source's mid, so the share reads
the bins the centre actually took; near +3 dB means that band's centred mid now lives on C.
Printed as a per-level median in the summary (no vocal stem exists; this is the honest readout).

Dynamics (round 7, upmix_dynamics.py): the band columns above cannot see level moving IN TIME,
which is what a tester's "compressed, kills rock in the chorus" means.  Per song and case,
against OFF (the same input, time-aligned), in 50 ms and 400 ms frames:
  gF/gT/gS/gR    gain trace level(upmix) - level(OFF), front stage (L R C), total (L R C Ls Rs),
                 total at the speakers, rear at the speakers (broadband, amp_at_speakers chain);
                 p5/p50/p95 and the p95-p5 spread.  On the PCM rear OFF has nothing to ratio
                 against, so the rear's own absolute level trace is reported (and classified:
                 does the rear go quiet in the chorus - trim/floor/guard squeezing exactly there).
  cvF/cvT/cvS/cvR  the trace over the loudest 10 % of 400 ms frames (classified by the OFF input
                 itself, so the upmix cannot pick its own jury) minus the rest: negative means the
                 loud part loses more than the quiet part, which is the "chorus compression".
  crF/crT        crest factor (peak/RMS, 1 s windows) median ON - OFF: sustained dynamic range.
  atF/atT        attack contrast (level 20-45 ms after an onset vs 50-75 ms before it, 60-8000 Hz,
                 median over the input's onsets) ON - OFF: do attacks still bite.
  gdu/gd95       the cabin guard from the renderer's --guard-trace records (held reduction +
                 trim, sampled once per 768-frame call): combined duty cycle in % and depth p95 in
                 dB; rgdu/rgd95/rm2_10/tm2_10 isolate the rear-only guard stage and slow trim
                 2-10 Hz modulation RMS (dB), and pm2_10 checks 2-10 Hz rear gain modulation
                 independently on the 300-1800 Hz PCM against the -18 dB pre-guard render.
                 Round 9 records (width 7) add lnk_duty/lnk95 (the linked stage alone), b2_duty/
                 b295 (its part bound on centre bus 2), cs50/cs05 (the centre trim's scale:
                 1.0 = the full move to C; below 1 the voice stayed partly phantom) - report-only.
The invariants: chorus/verse of the front stage, the total and the total at the speakers (cvF,
cvT, cvS - cvS includes the rear, so a rear-only chorus duck the listener hears is caught) and
crest/attack (cr*, at*) may not fall below their limit in limits().  The rear-guard telemetry
(rm2_10, tm2_10, rgdu) is report-only: max_limits() holds no caps yet.  cvR (rear at the speakers alone) is report-only: its OFF reference is the stereo
phantom leak into the rear circuits, which grows in the chorus while a centred chorus correctly
keeps the rear quiet (measured on m02: cvR -4.7 dB with the guard idle and cvS -0.2 dB).  The
renderer is probed once for --guard-trace; without it the guard columns print nan.

The centre gate (GUITAR round, report-only): gshut is the share of guard calls with the centre
move's section gate shut (the lead voice held phantom for that section, scene_render_hook
--gate-trace), gtog the latch's shut transitions per minute (a song above ~4/min would flicker
the centre image and is a finding, not a pass).
"""
import sys, os, glob, subprocess, tempfile, wave
from concurrent.futures import ThreadPoolExecutor
import numpy as np
from scipy.signal import butter, sosfilt

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
MASK = os.path.join(ROOT, 'models/scene-masknet-v2/scene_masknet_v2.bin')
LOOKAHEAD = int(os.environ.get('UPMIX_LOOKAHEAD', '0'))
if not 0 <= LOOKAHEAD <= 8:
    raise ValueError('UPMIX_LOOKAHEAD must be 0..8 controls')
LAT = 1024 + 512 * LOOKAHEAD
MASK_WORKER = int(os.environ.get('UPMIX_MASK_WORKER', '0'))
if MASK_WORKER not in (0, 1):
    raise ValueError('UPMIX_MASK_WORKER must be 0 or 1')
NORM_RMS_DB = -16.0
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import amp_at_speakers as atsp                                   # noqa: E402
import upmix_dynamics as udyn                                    # noqa: E402

PCM_COLS = ['mid', 'midLR', 'top', 'all', 'r-f', 'r-f 2-6k', 'duckF p5', 'duckR']
SPK_FRONT_COLS = [f'spk front {b}' for b in atsp.BAND_NAMES]
SPK_ZONE_COLS = [f'spk zone {b}' for b in atsp.BAND_NAMES]
SPK_TOTAL_COLS = [f'spk total {b}' for b in atsp.BAND_NAMES]
SPK_GATED = SPK_FRONT_COLS + SPK_ZONE_COLS + SPK_TOTAL_COLS
SPK_REST_COLS = ([f'spk centre {b}' for b in atsp.BAND_NAMES] + [f'spk rear {b}' for b in atsp.BAND_NAMES]
                 + [f'spk sub {b}' for b in atsp.BAND_NAMES])
# The invariants: the lowest value a column may take, in dB.  "mid" on INTENSE follows its front anchor
# (a band may give up 4.5 dB of the front); "duckF p5" on a master hotter than the norm level allows the
# front buses' own overflow, which no rear trim can remove.  At the speakers the front zone loses at
# most what the PCM mid anchor allows, per band; the total of every able driver in a band may fall 3 dB
# (path gains differ by about that when energy moves zones) - more is a range disappearing.  "zone"
# holds the same front-stage anchor with the centre paths included: what the stage keeps where the
# voice now plays (round 5 measured the move itself at >= -1.0 dB there even at the full share w = 1).
# Dynamics (round 7): the loud 10 % of the frames (the chorus) may not lose more than 1.5 dB
# (NORMAL) / 2.5 dB (INTENSE, the same headroom its front anchor has) against the rest of the song,
# judged where OFF is a real reference: the front stage and the total on the PCM (cvF, cvT) and the
# total over every able speaker (cvS - the rear is included there, so a rear-only chorus duck that
# the listener hears is caught).  Crest factor and attack contrast may not fall by more than
# 1.5 / 2.0 dB against OFF (cr*, at*); a song with fewer than four onsets cannot be judged on
# attack and prints nan, which never flags.  cvR (rear at the speakers alone) stays report-only:
# its OFF reference is the stereo phantom leak into the rear circuits (bus 4-7 carry 0.475/0.319
# of L/R), which GROWS in the chorus while a correctly centred chorus keeps the rear quiet - on a
# near-mono master (m02, L-R correlation 0.95) it reads -4.7 dB with the guard completely idle and
# the total at the speakers moving -0.2 dB: placement, not compression (measured, round 7 report).
def limits(level, tag):
    lim = {'mid': -5.5 if level == 'intense' else -3.0, 'top': -3.0, 'all': -1.5,
           'duckF p5': -2.0 if tag == 'loud' else -1.0}
    cv = -2.5 if level == 'intense' else -1.5
    lim.update({'cvF': cv, 'cvT': cv, 'cvS': cv, 'crF': -1.5, 'crT': -1.5,
                'atF': -2.0, 'atT': -2.0})
    front = -5.5 if level == 'intense' else -3.0
    for band in atsp.BAND_NAMES:
        lim[f'spk front {band}'] = front
        lim[f'spk zone {band}'] = front
        lim[f'spk total {band}'] = -3.0
    return lim


# Upper-bound caps on the guard's telemetry on unnormalised ("loud") masters.  Round 9 added the
# first one: b295 (centre bus 2's own ask, p95 over all guard calls of the song) <= 1.0 dB on loud
# rows - the centre trim takes the voice back to phantom, where bus 2 asks nothing, so a bus 2 that
# asks for a sustained part of a song means the mechanism regressed (a re-tune of centre_vocal, the
# spill cap or the input matrix that makes bus 2 ask like the pre-fix corpus's
# 1.3-1.6 dB) without encoding today's song floors.  Norm rows are never capped: the guard is idle
# there and every telemetry column reads 0.  The rear-stage caps round 8 proposed stay out: the
# riding it measured (rm2_10 up to 0.57 dB, rgdu up to 89 %) was not taken then and is unchanged.
def max_limits(level, tag):
    if tag != 'loud':
        return {}
    return {'b295': 1.0}

def rd(path):
    with wave.open(path) as w:
        return np.frombuffer(w.readframes(w.getnframes()), dtype='<i2').reshape(-1, w.getnchannels()).astype(np.float64) / 32768


def wr(path, x):
    with wave.open(path, 'wb') as w:
        w.setnchannels(x.shape[1]); w.setsampwidth(2); w.setframerate(48000)
        w.writeframes(np.round(np.clip(x, -1, 1) * 32767).astype('<i2').tobytes())


def bp(x, lo, hi):
    return sosfilt(butter(4, [lo, hi], btype='band', fs=48000, output='sos'), x, axis=0)


def db(a, b):
    return 10 * np.log10((a + 1e-16) / (b + 1e-16))


def power(x):
    return float(np.mean(x ** 2)) * x.shape[1] if x.ndim == 2 else float(np.mean(x ** 2))


def audit(renderer, path, level, tmp, spk, off_cache, trace=True, gate=False):
    name = os.path.splitext(os.path.basename(path))[0]
    x = rd(path)
    if len(x) < 48000 * 10:
        return []
    rms = 10 * np.log10(np.mean(x ** 2) + 1e-16)
    rows = []
    for tag, gain_db in (('loud', 0.0), ('norm', min(0.0, NORM_RMS_DB - rms))):
        if tag == 'norm' and gain_db > -0.5:
            continue                                   # already that quiet: the same render
        y = {}
        gtrace = None
        gtr = None
        gshut = gtog = np.nan
        for sc in (0.0, -18.0):
            src = os.path.join(tmp, f'{name}_{level}_{tag}_{int(sc)}_in.wav')
            dst = src.replace('_in.wav', '_out.wav')
            tr = src.replace('_in.wav', '_guard.f32')
            gtr = src.replace('_in.wav', '_gate.f32')
            wr(src, x * 10 ** ((gain_db + sc) / 20))
            cmd = [renderer, '--vehicle', 'on', '--level', level, '--mask-blob', MASK]
            if LOOKAHEAD:
                cmd += ['--lookahead', str(LOOKAHEAD)]
            if MASK_WORKER:
                cmd += ['--mask-worker', '1']
            if os.environ.get('UPMIX_VOC_BLOB'):          # the vocal net (hook/audio/scene_voc.h) under audit
                cmd += ['--voc-blob', os.environ['UPMIX_VOC_BLOB']]
            if trace and sc == 0.0:
                cmd += ['--guard-trace', tr]           # the guard acts on the real output only
            if gate and sc == 0.0:
                cmd += ['--gate-trace', gtr]
            cmd += [src, dst]
            subprocess.run(cmd, check=True, capture_output=True)
            y[sc] = rd(dst)[LAT:] * 10 ** (-sc / 20)
            if sc == 0.0 and trace:
                gtrace = np.fromfile(tr, dtype='<f4').reshape(-1, 7)
                os.remove(tr)
            if sc == 0.0 and gate and os.path.exists(gtr):
                grecs = np.fromfile(gtr, dtype='<f4').reshape(-1, 4)
                mins = len(grecs) * 768.0 / 48000.0 / 60.0   # one record per 768-frame process call
                shut = grecs[:, 1] < 0.5
                gshut = float(np.mean(shut)) * 100.0 if len(shut) else np.nan
                gtog = float(np.sum(shut[1:] & ~shut[:-1]) / mins) if mins > 0 else np.nan
                os.remove(gtr)
            elif sc == 0.0:
                gshut = gtog = np.nan                   # no gate trace this call: keep the columns nan
            os.remove(src); os.remove(dst)
        a, pre = y[0.0], y[-18.0]
        xi = (x * 10 ** (gain_db / 20))[:len(a)]
        B = 2400
        k = len(a) // B

        def duck(ch):
            return np.array([db(np.sum(a[i * B:(i + 1) * B][:, ch] ** 2) + 1e-12,
                                np.sum(pre[i * B:(i + 1) * B][:, ch] ** 2) + 1e-12) for i in range(k)])

        # At the speakers: ON is the scene render, OFF is the same song as stereo
        # (L R only) through the same chain.  OFF is computed once per song at
        # unity gain and rescaled here by the same gain_db the ON render got.
        n = len(a)
        off = off_cache.get(name)
        if off is None or off[0] != n:
            x6 = np.zeros((n, 6))
            x6[:, :2] = x[:n]
            # SpkFramePower reuses spk's cached per-length circuit responses
            off = (n, spk.group_band_power(x6),
                   udyn.SpkFramePower(spk, udyn.FRAME_SLOW).group_trace(x6),
                   udyn.SpkFramePower(spk, udyn.FRAME_FAST).group_trace(x6))
            off_cache[name] = off
        gain_pow = 10 ** (gain_db / 10)
        on = spk.group_band_power(a)
        lim = limits(level, tag)
        row = {
            'track': name, 'level': level, 'in': tag, 'rms': rms + gain_db,
            'mid': db(power(bp(a[:, :3], 250, 3000)), power(bp(xi, 250, 3000))),
            'midLR': db(power(bp(a[:, :2], 250, 3000)), power(bp(xi, 250, 3000))),
            'top': db(power(bp(a[:, :2], 6000, 16000)), power(bp(xi, 6000, 16000))),
            'all': db(power(bp(a[:, [0, 1, 2, 4, 5]], 300, 6000)), power(bp(xi, 300, 6000))),
            'r-f': db(power(bp(a[:, 4:6], 300, 4000)), power(bp(a[:, :3], 300, 4000))),
            'r-f 2-6k': db(power(bp(a[:, 4:6], 2000, 6000)), power(bp(a[:, :3], 2000, 6000))),
            'duckF p5': float(np.percentile(duck([0, 1, 2]), 5)),
            'duckR': float(np.mean(duck([4, 5]))),
        }
        for col in SPK_FRONT_COLS + SPK_ZONE_COLS + SPK_TOTAL_COLS + SPK_REST_COLS:
            _, g, band = col.split(' ', 2)
            row[col] = db(on[band][g], off[1][band][g] * gain_pow)
        # Report-only: the share of the input's mid the render's C channel took
        # per band (the C channel is exactly g * M, the moved centred mid; the
        # input mid is M plus every wide source's mid contribution).
        Cf = np.fft.rfft(a[:, 2])
        Mf = np.fft.rfft(0.5 * (xi[:, 0] + xi[:, 1]))
        fr = np.fft.rfftfreq(len(a), 1 / 48000)
        row['_cshare'] = {}
        for lo, hi in atsp.BANDS:
            i0 = int(np.searchsorted(fr, lo, 'left'))
            i1 = int(np.searchsorted(fr, hi, 'left'))
            row['_cshare'][f'{lo}-{hi}'] = db(float(np.sum(np.abs(Cf[i0:i1]) ** 2)),
                                              float(np.sum(np.abs(Mf[i0:i1]) ** 2)))
        # Bands where OFF is silent cannot flag: the ratio would be rounding noise.
        row['spk flags'] = []
        for col in SPK_GATED:
            _, g, band = col.split(' ', 2)
            if row[col] < lim[col] and off[1][band][g] * gain_pow >= atsp.OFF_FLOOR:
                row['spk flags'].append(col.removeprefix('spk '))
        row['_spk_off'] = off[1]
        # Dynamics (round 7): gain traces, chorus vs verse, crest, attack, guard.
        mask = udyn.chorus_mask(udyn.frame_power(xi, udyn.FRAME_SLOW))
        gF4, gT4, rear4 = udyn.stage_gain_traces(a, xi, udyn.FRAME_SLOW)
        gF5, gT5, _ = udyn.stage_gain_traces(a, xi, udyn.FRAME_FAST)
        onS4 = udyn.SpkFramePower(spk, udyn.FRAME_SLOW).group_trace(a)
        onS5 = udyn.SpkFramePower(spk, udyn.FRAME_FAST).group_trace(a)
        gS4 = udyn.gain_db(onS4[:, 2], off[2][:, 2])          # total at the speakers
        gR4 = udyn.gain_db(onS4[:, 1], off[2][:, 1])          # rear at the speakers
        gS5 = udyn.gain_db(onS5[:, 2], off[3][:, 2])
        crF, crT = udyn.crest_stage(a, xi)
        atF, atT = udyn.attack_stage(a, xi)
        gst = udyn.guard_stats(gtrace) if gtrace is not None else None
        pmod = udyn.pcm_rear_mod_db(a, pre)
        mlim = max_limits(level, tag)
        p = lambda tr: [float(np.percentile(tr, q)) for q in (5, 50, 95)]
        row.update({
            'cvF': udyn.chorus_verse(gF4, mask), 'cvT': udyn.chorus_verse(gT4, mask),
            'cvS': udyn.chorus_verse(gS4, mask), 'cvR': udyn.chorus_verse(gR4, mask),
            'cvRp': udyn.chorus_verse(rear4, mask),           # rear's own level: chorus vs verse
            'crF': crF, 'crT': crT,
            'atF': atF if atF is not None else np.nan,
            'atT': atT if atT is not None else np.nan,
            'gdu': gst['duty'] if gst else np.nan,
            'gd95': gst['p95'] if gst else np.nan,
            'lnk_duty': gst['lnk_duty'] if gst else np.nan,
            'lnk95': gst['lnk_p95'] if gst else np.nan,
            'b2_duty': gst['b2_duty'] if gst else np.nan,
            'b295': gst['b2_p95'] if gst else np.nan,
            'cs50': gst['cs_p50'] if gst else np.nan,
            'rgdu': gst['rear_duty'] if gst else np.nan,
            'rgd95': gst['rear_p95'] if gst else np.nan,
            'rm2_10': gst['rear_mod_2_10'] if gst else np.nan,
            'tm2_10': gst['trim_mod_2_10'] if gst else np.nan,
            'pm2_10': pmod['b2_10'],
            'gshut': gshut, 'gtog': gtog,
            '_gst': gst, '_pmod': pmod,
            '_tr': (gF4, gT4, gS4, gR4, rear4, gF5, gT5, gS5), '_trp': (p(gF4), p(gT4), p(gS4), p(gR4)),
        })
        row['flags'] = ([c for c in lim if not c.startswith('spk ') and row[c] < lim[c]] +
                        [c for c in mlim if row[c] > mlim[c]])
        rows.append(row)
    return rows


def probe_guard_trace(renderer, tmp):
    """The dynamics guard columns need a renderer with --guard-trace (round 7
    on); one tiny render decides, so older binaries still audit."""
    p = os.path.join(tmp, 'probe_in.wav')
    out, tr = p.replace('_in', '_out'), p.replace('_in.wav', '_guard.f32')
    wr(p, np.zeros((4800, 2)))
    r = subprocess.run([renderer, '--vehicle', 'on', '--level', 'normal', '--guard-trace', tr, p, out],
                       capture_output=True)
    for f in (p, out, tr):
        if os.path.exists(f):
            os.remove(f)
    return r.returncode == 0


def probe_gate_trace(renderer, tmp):
    """Same probe for the centre gate's --gate-trace (GUITAR round on); an
    older binary refuses the flag and the gate columns print nan."""
    p = os.path.join(tmp, 'gprobe_in.wav')
    out, tr = p.replace('_in', '_out'), p.replace('_in.wav', '_gate.f32')
    wr(p, np.zeros((4800, 2)))
    r = subprocess.run([renderer, '--vehicle', 'on', '--level', 'normal', '--gate-trace', tr, p, out],
                       capture_output=True)
    for f in (p, out, tr):
        if os.path.exists(f):
            os.remove(f)
    return r.returncode == 0


def main():
    if len(sys.argv) < 3:
        print(__doc__); return 2
    renderer, corpus = sys.argv[1], sys.argv[2]
    levels = 'normal,intense'
    if '--levels' in sys.argv:
        levels = sys.argv[sys.argv.index('--levels') + 1]
    songs = sorted(glob.glob(os.path.join(corpus, '*.wav')))
    spk = atsp.SpeakerModel()
    off_cache = {}                                        # song -> (n, OFF group powers); shared across levels
    jobs = [(s, lv) for s in songs for lv in levels.split(',')]
    with tempfile.TemporaryDirectory() as tmp, ThreadPoolExecutor(max_workers=int(os.environ.get("UPMIX_AUDIT_JOBS", "3"))) as ex:
        trace = probe_guard_trace(renderer, tmp)
        if not trace:
            print('note: renderer has no --guard-trace; the guard columns print nan')
        gate = probe_gate_trace(renderer, tmp)
        if not gate:
            print('note: renderer has no --gate-trace; the gate columns print nan')
        results = list(ex.map(lambda j: audit(renderer, j[0], j[1], tmp, spk, off_cache, trace, gate), jobs))
    rows = [r for rs in results for r in rs]
    cols = PCM_COLS
    print(f"{'track':8s} {'level':8s} {'in':5s} {'rms':>6s} " + ' '.join(f'{c:>9s}' for c in cols) + '  flags')
    for r in sorted(rows, key=lambda r: (r['level'], r['in'], r['track'])):
        print(f"{r['track']:8s} {r['level']:8s} {r['in']:5s} {r['rms']:6.1f} " +
              ' '.join(f'{r[c]:9.1f}' for c in cols) + '  ' + ','.join(r['flags']))
    print()
    print(f"at the speakers, dB vs the same song OFF through the same amp chain "
          f"(front = door mid/tweeter + woofer; 3D pair unfed in the B=0 hypothesis)")
    heads = ([f'f{b}' for b in atsp.BAND_NAMES] + [f'z{b}' for b in atsp.BAND_NAMES]
             + [f't{b}' for b in atsp.BAND_NAMES])
    print(f"{'track':8s} {'level':8s} {'in':5s} {'rms':>6s} " + ' '.join(f'{h:>9s}' for h in heads) + '  flags')
    for r in sorted(rows, key=lambda r: (r['level'], r['in'], r['track'])):
        print(f"{r['track']:8s} {r['level']:8s} {r['in']:5s} {r['rms']:6.1f} " +
              ' '.join(f'{r[c]:9.1f}' for c in SPK_FRONT_COLS + SPK_ZONE_COLS + SPK_TOTAL_COLS) +
              '  ' + ','.join(r['spk flags']))
    print()
    heads = [f'c{b}' for b in atsp.BAND_NAMES] + [f'r{b}' for b in atsp.BAND_NAMES] + [f's{b}' for b in atsp.BAND_NAMES]
    print(f"{'track':8s} {'level':8s} {'in':5s} {'rms':>6s} " + ' '.join(f'{h:>8s}' for h in heads))
    for r in sorted(rows, key=lambda r: (r['level'], r['in'], r['track'])):
        print(f"{r['track']:8s} {r['level']:8s} {r['in']:5s} {r['rms']:6.1f} " +
              ' '.join(f'{r[c]:8.1f}' for c in SPK_REST_COLS))
    print()
    # Dynamics (round 7): gain traces in dB vs OFF.  gS/gR broadband over the
    # able circuits; cv* = trace over the loudest 10 % of 400 ms frames minus
    # the rest (negative = the loud part loses more = "chorus compression");
    # cr/at = crest and attack contrast median ON - OFF; gT5f/gS5f = total PCM
    # and total-speaker 50 ms spreads; guard duty in %, depth p95 in dB.
    heads = (['gF5', 'gF50', 'gF95', 'gFsp', 'gT5', 'gT50', 'gT95', 'gTsp',
              'gS5', 'gS50', 'gS95', 'gSsp', 'gR5', 'gR50', 'gR95', 'gRsp',
              'rp50', 'rpsp', 'cvF', 'cvT', 'cvS', 'cvR', 'cvRp', 'crF', 'crT',
              'atF', 'atT', 'gT5f', 'gS5f', 'gdu', 'gd95',
              'rgdu', 'rgd95', 'rm2_10', 'tm2_10', 'pm2_10', 'gshut', 'gtog'])
    fine_cols = {'rgd95', 'rm2_10', 'tm2_10', 'pm2_10'}
    dyn_cols = ['cvF', 'cvT', 'cvS', 'cvR', 'cvRp', 'crF', 'crT', 'atF', 'atT',
                'gdu', 'gd95', 'rgdu', 'rgd95', 'rm2_10', 'tm2_10', 'pm2_10']
    print(f"dynamics, dB vs OFF (400 ms frames unless 'f' = 50 ms; gF front PCM, gT total PCM, "
          f"gS total at speakers, gR rear at speakers, rp rear PCM own level)")
    print(f"{'track':8s} {'level':8s} {'in':5s} " + ' '.join(f'{h:>6s}' for h in heads) + '  flags')
    for r in sorted(rows, key=lambda r: (r['level'], r['in'], r['track'])):
        gF4, gT4, gS4, gR4, rear4, gF5, gT5, gS5 = r['_tr']
        tr = {}
        for tag, trc in (('F', gF4), ('T', gT4), ('S', gS4), ('R', gR4)):
            p5, p50, p95 = np.percentile(trc, (5, 50, 95))
            tr[f'g{tag}5'], tr[f'g{tag}50'], tr[f'g{tag}95'], tr[f'g{tag}sp'] = p5, p50, p95, p95 - p5
        rp5, tr['rp50'], rp95 = np.percentile(rear4, (5, 50, 95))
        tr['rpsp'] = rp95 - rp5
        tr['gT5f'] = float(np.percentile(gT5, 95) - np.percentile(gT5, 5))
        tr['gS5f'] = float(np.percentile(gS5, 95) - np.percentile(gS5, 5))
        tr['gdu'], tr['gd95'] = r['gdu'], r['gd95']
        tr['gshut'], tr['gtog'] = r['gshut'], r['gtog']
        df = [tr[c] if c in tr else r[c] for c in heads]
        df = [d if np.isfinite(d) else float('nan') for d in df]
        dflags = [c for c in r['flags'] if c in dyn_cols]
        cells = ' '.join(f'{d:6.2f}' if h in fine_cols else f'{d:6.1f}' for h, d in zip(heads, df))
        print(f"{r['track']:8s} {r['level']:8s} {r['in']:5s} {cells}  " + ','.join(dflags))
    print()
    for lv in levels.split(','):
        for tag in ('loud', 'norm'):
            sel = [r for r in rows if r['level'] == lv and r['in'] == tag]
            if not sel:
                continue
            print(f"{lv:8s} {tag:5s} {len(sel):2d} songs: worst " +
                  ', '.join(f"{c} {min(r[c] for r in sel):.1f}" for c in ['mid', 'top', 'all', 'duckF p5']) +
                  f" | median r-f {np.median([r['r-f'] for r in sel]):.1f}, r-f 2-6k {np.median([r['r-f 2-6k'] for r in sel]):.1f}"
                  f" | flagged {sum(1 for r in sel if r['flags'])}")
            for g, cols_g in (('front', SPK_FRONT_COLS), ('zone', SPK_ZONE_COLS), ('total', SPK_TOTAL_COLS)):
                worst_col = min(cols_g, key=lambda c: min(r[c] for r in sel))
                print(f"spk {g:7s} {tag:5s} {len(sel):2d} songs: worst {worst_col.removeprefix('spk ')} "
                      f"{min(r[worst_col] for r in sel):.1f} | per-band worst " +
                  ', '.join(f"{c.split(' ', 2)[2]} {min(r[c] for r in sel):.1f}" for c in cols_g) +
                  f" | flagged {sum(1 for r in sel if r['spk flags'])}")
            rest = ', '.join(f"{c.split(' ', 2)[2]} {min(r[c] for r in sel):.1f}"
                             for grp in ('centre', 'rear', 'sub')
                             for c in [f'spk {grp} {b}' for b in atsp.BAND_NAMES]
                             if all(r['_spk_off'][c.split(' ', 2)[2]][grp] >= atsp.OFF_FLOOR for r in sel))
            print(f"spk report-only {tag:5s} (worst, measurable bands): centre/rear/sub {rest}")
            print(f"cshare {tag:5s} {len(sel):2d} songs: median dB of C channel / input mid "
                  f"(the bins the centre took; 220 Hz-6 kHz eligible): " +
                  ', '.join(f"{b} {np.median([r['_cshare'][b] for r in sel]):+.1f}"
                            for b in atsp.BAND_NAMES[2:7]))
            med = lambda c: np.nanmedian([r[c] for r in sel])
            print(f"dyn   {tag:5s} {len(sel):2d} songs: median chorus-verse (loud 10 % minus rest, "
                  f"negative = chorus compression) cvF {med('cvF'):+.1f} cvT {med('cvT'):+.1f} "
                  f"cvS {med('cvS'):+.1f} cvR {med('cvR'):+.1f} rear-own {med('cvRp'):+.1f}"
                  f" | crest ON-OFF crF {med('crF'):+.1f} crT {med('crT'):+.1f}"
                  f" | attack ON-OFF atF {med('atF'):+.1f} atT {med('atT'):+.1f}")
            worst = sorted(sel, key=lambda r: r['cvT'])[:3]
            print(f"dyn   {tag:5s} worst cvT: " + ', '.join(f"{r['track']} {r['cvT']:+.1f}" for r in worst) +
                  f"; worst cvS: " + ', '.join(f"{r['track']} {r['cvS']:+.1f}"
                                              for r in sorted(sel, key=lambda r: r['cvS'])[:3]))
            if sel[0]['_gst'] is not None:
                gd = lambda c: np.nanmedian([r['_gst'][c] for r in sel])
                pm = lambda c: np.nanmedian([r['_pmod'][c] for r in sel])
                w_rm = max(sel, key=lambda r: r['rm2_10'])
                w_tm = max(sel, key=lambda r: r['tm2_10'])
                print(f"guard {tag:5s} {len(sel):2d} songs: median duty {gd('duty'):.1f} %, "
                      f"depth p50 {gd('p50'):.2f} dB p95 {gd('p95'):.2f} dB, attacks {gd('atk_pm'):.1f}/min, "
                      f"slew p95 {gd('slew_p95'):.0f} dB/s, trim p50 {gd('trim_p50'):.2f} dB "
                      f"p95 {gd('trim_p95'):.2f} dB")
                print(f"guard-rear {tag:5s} {len(sel):2d} songs: median duty {gd('rear_duty'):.1f} %, "
                      f"depth p50 {gd('rear_p50'):.2f} dB p95 {gd('rear_p95'):.2f} dB, "
                      f"attacks {gd('rear_atk_pm'):.1f}/min, slew p95 {gd('rear_slew_p95'):.0f} dB/s, "
                      f"mod <2/{'2-10'}/{'>10'} Hz {gd('rear_mod_lt2'):.2f}/{gd('rear_mod_2_10'):.2f}/{gd('rear_mod_gt10'):.2f} dB "
                      f"(worst rm2_10 {w_rm['track']} {w_rm['rm2_10']:.2f} dB, tm2_10 {w_tm['track']} {w_tm['tm2_10']:.2f} dB) "
                      f"| PCM 300-1800 Hz 2-10/>10 Hz {pm('b2_10'):.2f}/{pm('gt10'):.2f} dB")
                if 'lnk_duty' in sel[0]['_gst']:
                    wb2 = max(sel, key=lambda r: r['b2_duty'])
                    print(f"guard-ctr {tag:5s} {len(sel):2d} songs: median linked duty {gd('lnk_duty'):.1f} %, "
                          f"depth p50 {gd('lnk_p50'):.2f} dB p95 {gd('lnk_p95'):.2f} dB, "
                          f"bound on bus 2 {gd('bus2_share') * 100:.0f} % of binds "
                          f"(worst bus-2 duty {wb2['track']} {wb2['b2_duty']:.1f} %), "
                          f"centre scale p50 {gd('cs_p50'):.3f} p05 {gd('cs_p05'):.3f}")
                if np.isfinite(sel[0]['gshut']):
                    wg = max(sel, key=lambda r: r['gtog'])
                    over = ', '.join(f"{r['track']} {r['gtog']:.2f}/min" for r in sel if r['gtog'] > 4.0)
                    print(f"gate    {tag:5s} {len(sel):2d} songs: median shut {med('gshut'):.1f} % of calls, "
                          f"median shut transitions {med('gtog'):.2f}/min "
                          f"(worst {wg['track']} {wg['gtog']:.2f}/min; over 4/min: {over or 'none'})")
    print()
    print('3D pair (upper A-pillar, dash side): unfed circuits under the bank-1 row-1 B=0 hypothesis;')
    print('not judgeable at the speakers until a first-B scenario is proven. Partial driver-band')
    print('coverage per band/group is documented in amp_at_speakers.PARTIAL.')
    return 1 if any(r['flags'] or r['spk flags'] for r in rows) else 0


if __name__ == '__main__':
    sys.exit(main())
