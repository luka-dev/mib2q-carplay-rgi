#!/usr/bin/env python3
"""Time-domain dynamics of an upmix render against OFF (round 7).

"Does it kill rock?" is not a band-level question: rounds 1-5 repaired the bands,
and the gate's band columns cannot see level moving IN TIME.  This module turns
a 6-channel ON render and its stereo OFF input (both already time-aligned, i.e.
the latency sliced off) into per-song dynamics numbers:

  gain trace g(t)   per non-overlapping frame, level(ON) - level(OFF) in dB, for
                    the front stage (L R C), the total (L R C Ls Rs) and, at the
                    speakers (SpkFramePower below), the total and the rear; at
                    50 ms and 400 ms.  Its p5/p50/p95 and the p95-p5 spread say
                    how much the gain moves; the p5 is the worst sustained loss.
  chorus vs verse   the same trace averaged over the loudest CHORUS_SHARE of
                    400 ms frames (classified by the OFF input, so the upmix
                    cannot influence the split) minus the rest: a negative value
                    is the loud part losing more than the quiet part, which is
                    what a tester hears as "compressed, very audible in the
                    chorus".  On the PCM rear there is no OFF to ratio against
                    (OFF has no rear), so the rear's own absolute trace is
                    classified the same way instead: a falling rear level in the
                    chorus is trim/floor/guard squeezing exactly there.
  crest factor      peak/RMS per 1 s window, median difference ON - OFF: sustained
                    dynamic range of the whole mix (limiter-like behaviour lowers it).
  attack contrast   level in [20 ms, 45 ms] after an onset minus the level in
                    [-75 ms, -50 ms] before it, in 60-8000 Hz, median over the
                    onsets of the OFF input: whether the first 25 ms of an attack
                    still bites.  Onsets: 20 ms windows every 5 ms, a >6 dB jump
                    over the preceding 25 ms minimum, deduplicated to one per
                    100 ms, the strongest 300 kept.
  guard telemetry   from the renderer's --guard-trace records (one per
                    768-frame call, i.e. the held state carried into the next
                    call): duty cycle, depth percentiles of the combined and
                    rear-only reductions, their modulation rate (attack events
                    per minute, p95 slew in dB/s, and Parseval rate-band RMS in
                    <2, 2-10 and >10 Hz), plus an independent PCM rear-gain
                    modulation check in 300-1800 Hz.  Round 9 records of width
                    7 ([linked, rears, spill, tx_scale, centre_scale, bus2-held,
                    last-bind-bus]) also read the linked stage alone, the linked
                    reduction attributable to centre bus 2, the centre trim's
                    scale and which bus bound the linked events.

Every function is pure math on arrays so the self-test can pin it with
synthetic signals; the only coupling to the audit is the SpkFramePower adapter,
which reuses amp_at_speakers.SpeakerModel's cached per-length circuit responses
(the same frequency grids as the full-signal path) - test_upmix_dynamics.py
checks the frame sums against that full-signal path (Parseval), the bug class
round 1's adapter taught us to fear.
"""
import numpy as np

SR = 48000
FRAME_FAST = 2400                                   # 50 ms
FRAME_SLOW = 19200                                  # 400 ms
CREST_WIN = SR                                      # 1 s
CHORUS_SHARE = 0.10
ATTACK_LO, ATTACK_HI = 60, 8000                     # the band attacks live in
_GUARD_FLOOR_DB = 0.01                              # reduction over this counts as active


def frame_power(x, n):
    """[samples, ch] (or [samples]) -> [frames] mean power per non-overlapping
    n-sample frame (summed over channels, the audit's power() convention)."""
    if x.ndim == 1:
        x = x[:, None]
    k = len(x) // n
    v = np.ascontiguousarray(x[:k * n]).reshape(k, n, x.shape[1])
    return np.einsum('kfc,kfc->k', v, v) / n


def gain_db(on, off):
    return 10.0 * np.log10((on + 1e-16) / (off + 1e-16))


def chorus_mask(off_pow, share=CHORUS_SHARE):
    """The loudest `share` of frames, classified by the OFF signal itself."""
    k = len(off_pow)
    n = max(1, int(round(k * share)))
    thr = np.sort(off_pow)[k - n]                    # the n-th loudest power
    return off_pow >= thr


def chorus_verse(g, mask):
    """mean trace over the loud frames minus over the rest (dB)."""
    return float(g[mask].mean() - g[~mask].mean())


def crest_db(x, win=CREST_WIN):
    """peak/RMS per 1 s window in dB (summed over channels); returns per-window."""
    k = len(x) // win
    v = np.ascontiguousarray(x[:k * win]).reshape(k, win, x.shape[1])
    peak = np.abs(v).max(axis=(1, 2))
    rms = np.sqrt(np.einsum('kfc,kfc->k', v, v) / (win * x.shape[1]))
    return 20.0 * np.log10((peak + 1e-12) / (rms + 1e-16))


def onsets(total, hop=240, win=960, jump_db=6.0, dedup=4800, max_n=300):
    """Onset positions (samples) of the OFF total signal: 20 ms windows every
    5 ms, a >jump_db rise over the previous 25 ms minimum, deduplicated to one
    per `dedup` samples, the strongest `max_n` kept."""
    x = total[:, 0] + total[:, 1] if total.ndim == 2 else total
    c = np.concatenate(([0.0], np.cumsum(x * x)))
    idx = np.arange(0, len(x) - win, hop)
    s = c[idx + win] - c[idx]
    db = 10.0 * np.log10(s / win + 1e-16)
    prev = np.full(len(db), 1e30)                    # +inf: windows with no past never fire
    for back in range(1, 6):                         # min of the previous 25 ms
        prev[back:] = np.minimum(prev[back:], db[:-back])
    cand = np.flatnonzero((db - prev > jump_db)[5:]) + 5   # a full previous 25 ms must exist
    kept, last = [], -dedup
    for i in cand:
        if idx[i] - last >= dedup:
            kept.append(i)
            last = idx[i]
    if not kept:
        return np.empty(0, dtype=np.int64)
    kept = np.array(kept)
    if len(kept) > max_n:                            # the strongest first
        kept = kept[np.argsort(db[kept] - prev[kept])[-max_n:]]
    return np.sort(idx[kept])


def attack_contrast(x, pos, pre=(3600, 2400), post=(960, 2160)):
    """Median [20 ms, 45 ms]-after minus [-75 ms, -50 ms]-before level (dB) at
    the given onset positions; None when fewer than 4 onsets can be scored."""
    out = []
    for p in pos:
        if p < pre[0] or p + post[1] > len(x):
            continue
        a = float(np.mean(x[p - pre[0]:p - pre[1]] ** 2))
        b = float(np.mean(x[p + post[0]:p + post[1]] ** 2))
        out.append(10.0 * np.log10((b + 1e-16) / (a + 1e-16)))
    return float(np.median(out)) if len(out) >= 4 else None


def stage_gain_traces(a, xi, frame):
    """PCM gain traces of a 6-channel render `a` against its stereo OFF input
    `xi` (time-aligned), per `frame`-sample frame:
    front stage (L R C vs L R 0), total (L R C Ls Rs vs L R), and the rear's
    own absolute level in dB (OFF has no rear to ratio against)."""
    off_front = np.column_stack([xi, np.zeros(len(xi))])
    g_front = gain_db(frame_power(a[:, :3], frame), frame_power(off_front, frame))
    g_total = gain_db(frame_power(a[:, [0, 1, 2, 4, 5]], frame), frame_power(xi, frame))
    rear = 10.0 * np.log10(frame_power(a[:, 4:6], frame) + 1e-16)
    return g_front, g_total, rear


def crest_stage(a, xi):
    """Median crest factor ON - OFF for the front stage and the total."""
    off_front = np.column_stack([xi, np.zeros(len(xi))])
    f = float(np.median(crest_db(a[:, :3])) - np.median(crest_db(off_front)))
    t = float(np.median(crest_db(a[:, [0, 1, 2, 4, 5]])) - np.median(crest_db(xi)))
    return f, t


def attack_stage(a, xi):
    """Attack contrast ON - OFF (median over the input's onsets) for the front
    stage and the total, in ATTACK_LO..ATTACK_HI; None when too few onsets."""
    from scipy.signal import butter, sosfilt
    sos = butter(4, [ATTACK_LO, ATTACK_HI], btype='band', fs=SR, output='sos')
    filt = lambda z: sosfilt(sos, z, axis=0)
    pos = onsets(xi)
    off_front = np.column_stack([xi, np.zeros(len(xi))])
    stages = ((filt(a[:, :3]), filt(off_front)), (filt(a[:, [0, 1, 2, 4, 5]]), filt(xi)))
    out = []
    for on, off in stages:
        c_on, c_off = attack_contrast(on, pos), attack_contrast(off, pos)
        out.append(c_on - c_off if c_on is not None and c_off is not None else None)
    return tuple(out)


def rate_spectrum_db(trace_db, dt):
    """Exact one-sided rFFT Parseval split of AC modulation RMS (dB) of a
    uniformly sampled dB trace into (0, 2), [2, 10) and [10, fs/2] Hz."""
    x = np.asarray(trace_db, dtype=np.float64)
    n = len(x)
    if n < 2:
        return {'ac_rms': 0.0, 'lt2': 0.0, 'b2_10': 0.0, 'gt10': 0.0}
    ac = x - x.mean()
    spec = np.fft.rfft(ac)
    freqs = np.fft.rfftfreq(n, dt)
    w = np.full(len(spec), 2.0)
    w[0] = 1.0
    if n % 2 == 0:
        w[-1] = 1.0
    psd = w * (spec.real ** 2 + spec.imag ** 2) / (n * n)
    return {
        'ac_rms': float(np.sqrt(np.mean(ac ** 2))),
        'lt2': float(np.sqrt(psd[(freqs > 0.0) & (freqs < 2.0)].sum())),
        'b2_10': float(np.sqrt(psd[(freqs >= 2.0) & (freqs < 10.0)].sum())),
        'gt10': float(np.sqrt(psd[freqs >= 10.0].sum())),
    }


def pcm_rear_mod_db(a, pre, block=768, band=(300, 1800)):
    """Independent PCM modulation rate spectrum (dB) of the rendered rear (Ls/Rs)
    against its -18 dB pre-guard scene reference `pre` in `band` (300-1800 Hz sits
    inside rear_trim_quad's flat region so static high-band tilt cannot read as
    time modulation; frames >50 dB below peak rear power hold the median gain so
    silent intros/gaps do not inject 0/0 step edges).  Reads no guard telemetry."""
    from scipy.signal import butter, sosfilt
    sos = butter(4, list(band), btype='band', fs=SR, output='sos')
    p_on = frame_power(sosfilt(sos, a[:, 4:6], axis=0), block)
    p_pre = frame_power(sosfilt(sos, pre[:, 4:6], axis=0), block)
    if len(p_pre) < 2 or p_pre.max() <= 1e-15:
        return {'ac_rms': 0.0, 'lt2': 0.0, 'b2_10': 0.0, 'gt10': 0.0}
    live = p_pre >= p_pre.max() * 1e-5
    g = gain_db(p_on, p_pre)
    if not live.all() and live.any():
        g = g.copy()
        g[~live] = float(np.median(g[live]))
    return rate_spectrum_db(g, block / SR)


def guard_stats(rows, block=768):
    """Renderer --guard-trace records [k,>=4] -> duty / depth / modulation of the
    combined (linked and rears compose multiplicatively) and rear-only guard
    reductions and the rear trim.  One row per `block` frames.  Width >= 7
    (round 9: [linked, rears, spill, tx_scale, centre_scale, bus2-held,
    last-bind-bus]) also reads the linked stage alone, its centre-bus-2
    attributable part, the centre trim's scale and the binding-bus histogram."""
    linked, rears = rows[:, 0], rows[:, 1]
    comb = 1.0 - (1.0 - linked) * (1.0 - rears)
    dt = block / SR
    depth = -20.0 * np.log10(1.0 - comb + 1e-9)
    active = depth > _GUARD_FLOOR_DB
    slew = np.abs(np.diff(depth)) / dt
    r_depth = -20.0 * np.log10(1.0 - rears + 1e-9)
    r_active = r_depth > _GUARD_FLOOR_DB
    r_slew = np.abs(np.diff(r_depth)) / dt
    r_mod = rate_spectrum_db(r_depth, dt)
    trim = -20.0 * np.log10(np.maximum(rows[:, 3], 1e-12))
    t_mod = rate_spectrum_db(trim, dt)
    n_s = len(rows) * dt
    out = {
        'duty': float(active.mean()) * 100.0,
        'p50': float(np.percentile(depth[active], 50)) if active.any() else 0.0,
        'p95': float(np.percentile(depth[active], 95)) if active.any() else 0.0,
        'atk_pm': float(np.sum(np.diff(comb) > 0.01)) / (n_s / 60.0) if n_s > 0 else 0.0,
        'slew_p95': float(np.percentile(slew, 95)),
        'rear_duty': float(r_active.mean()) * 100.0,
        'rear_p50': float(np.percentile(r_depth[r_active], 50)) if r_active.any() else 0.0,
        'rear_p95': float(np.percentile(r_depth[r_active], 95)) if r_active.any() else 0.0,
        'rear_atk_pm': float(np.sum(np.diff(rears) > 0.01)) / (n_s / 60.0) if n_s > 0 else 0.0,
        'rear_slew_p95': float(np.percentile(r_slew, 95)) if len(r_slew) else 0.0,
        'rear_mod_ac': r_mod['ac_rms'],
        'rear_mod_lt2': r_mod['lt2'],
        'rear_mod_2_10': r_mod['b2_10'],
        'rear_mod_gt10': r_mod['gt10'],
        'trim_p50': float(np.percentile(trim, 50)),
        'trim_p95': float(np.percentile(trim, 95)),
        'trim_mod_2_10': t_mod['b2_10'],
    }
    if rows.shape[1] >= 7:
        l_depth = -20.0 * np.log10(1.0 - linked + 1e-9)
        l_active = l_depth > _GUARD_FLOOR_DB
        l_mod = rate_spectrum_db(l_depth, dt)
        b2 = rows[:, 5]
        b_depth = -20.0 * np.log10(1.0 - b2 + 1e-9)
        b_active = b_depth > _GUARD_FLOOR_DB
        bus = rows[:, 6]
        bound = bus >= 0
        cs = rows[:, 4]
        out.update({
            'lnk_duty': float(l_active.mean()) * 100.0,
            'lnk_p50': float(np.percentile(l_depth[l_active], 50)) if l_active.any() else 0.0,
            'lnk_p95': float(np.percentile(l_depth[l_active], 95)) if l_active.any() else 0.0,
            'lnk_mod_2_10': l_mod['b2_10'],
            'b2_duty': float(b_active.mean()) * 100.0,
            'b2_p50': float(np.percentile(b_depth[b_active], 50)) if b_active.any() else 0.0,
            # over all calls, not only the active ones: once the centre trim holds the voice phantom the
            # only bus-2 asks left are the entry moments, and a p95 of those alone says nothing about the song
            'b2_p95': float(np.percentile(b_depth, 95)),
            'b2_mod_2_10': rate_spectrum_db(b_depth, dt)['b2_10'],
            'cs_p50': float(np.median(cs)),
            'cs_p05': float(np.percentile(cs, 5)),
            'bus_binds': float(bound.mean()) * 100.0,
            'bus2_share': float(np.mean(bus[bound] == 2.0)) if bound.any() else 0.0,
            'bus_modal': float(np.bincount(bus[bound].astype(int) if bound.any() else np.array([], int),
                                           minlength=10).argmax()),
        })
    return out


class SpkFramePower:
    """Per-frame band power at the amplifier's output circuits, aggregated to
    the judged groups ('front', 'rear', 'total'), from a 6-channel signal cut
    into non-overlapping `frame`-sample frames.

    Reuses SpeakerModel's cached response matrices for the frame length: the
    frame FFT sees the same |H|^2 rows and the same input matrix as the
    full-signal path, so frame sums and the full-signal power agree up to the
    band-edge bins at the coarser grid (checked by the self-test).
    """
    GROUPS = ('front', 'rear', 'total')

    def __init__(self, spk, frame):
        self.frame = frame
        self._prep = spk._bands_for(frame)           # [(i0, i1, mag2 16 x bins), ...]
        mt = spk.chain.M                             # buses x inputs
        self._mt = np.asarray(mt.T, dtype=np.complex128)   # inputs x buses, as the audit uses it
        self._src = [spk.src[o] for o in range(16)]
        self._active = [o for o in range(16) if self._src[o] >= 0]
        # circuits able per (band index, group), straight from the model's audit
        self._circ = [{g: [o for o in spk._agg[bi][g]] for g in self.GROUPS}
                      for bi in range(len(self._prep))]

    def frame_group_band_power(self, x6, chunk=48):
        """[samples, 6] -> [frames, bands, len(GROUPS)] band power per group."""
        n, k = self.frame, len(x6) // self.frame
        out = np.zeros((k, len(self._circ), len(self.GROUPS)))
        for c0 in range(0, k, chunk):
            c1 = min(c0 + chunk, k)
            x = np.ascontiguousarray(x6[c0 * n:c1 * n]).reshape(c1 - c0, n, 6)
            spec = np.fft.rfft(x, axis=1)            # [c, bins, 6]
            for bi, (i0, i1, mag2) in enumerate(self._prep):
                u2 = spec[:, i0:i1, :] @ self._mt     # [c, bins, 8] complex
                u2 = u2.real ** 2 + u2.imag ** 2
                p = np.zeros((c1 - c0, 16))           # the audit's 2/n band power
                for o in self._active:
                    p[:, o] = u2[:, :, self._src[o]] @ mag2[o]
                for gi, g in enumerate(self.GROUPS):
                    out[c0:c1, bi, gi] = p[:, self._circ[bi][g]].sum(axis=1) * (2.0 / n)
        return out

    def group_trace(self, x6):
        """Broadband (all able bands summed) per-frame power per group."""
        return self.frame_group_band_power(x6).sum(axis=1)   # [frames, 3]
