#!/usr/bin/env python3
"""Test of tools/stereo-upmix-render/amp_at_speakers.py (the audit's chain adapter).

The adapter predicts, from the static A path alone, the electrical band power
that reaches each J525 output circuit.  These checks pin it to the verified
model and to the documentation:

  1. analytic |H| equals amp_dsp_chain.AmpChain.response() on a frequency
     sweep for every fed circuit and input (the audited frequency-domain path);
  2. a tone on one MOST input, rendered through AmpChain.process() in the time
     domain, lands on exactly the circuits the documented matrix feeds and at
     the level the adapter predicts;
  3. the adapter's matrix equals the documented bank-1 matrix of
     docs/audio/VIRTUAL_CABIN_AND_AMP_RE.md (with the writer's -99 dB clamp);
  4. summed band power equals exact 40 Hz-16 kHz power per circuit (guards
     the band slicing and the Parseval factor);
  5. per-circuit able bands: group_band_power counts rear door tweeters
     (circuits 8/9) up to 16 kHz while excluding C-pillar effect cones
     (circuits 6/7) above 5 kHz, and separates woofer/mid/tweeter circuits
     within front and centre;
  6. the amplifier's centre bus is derived: it is fed from L + R (2 x -8 dB)
     MORE than from C (-3 dB), which is why moving a centred voice to C
     (centre_vocal's rule, round 5) cannot starve the centre circuits - the
     phantom centre already drives them, and C itself drives the bus harder;
  7. moving a centred tone to C by the engine's rule (L = R = (1 - w) M,
     C = sqrt(2 w (2 - w)) M) keeps the front-stage electrical power - the
     audit's 'zone' group, front + centre - within [-1.5, +3.5] dB of the
     phantom for w in {0.5, 1} on third-octave probes 250 Hz-6.3 kHz (round 5
     measured the same property band-by-band on noise: worst -0.9 dB at w = 1).

  python3 tools/stereo-upmix-render/test_amp_at_speakers.py
"""
import os
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import amp_at_speakers as atsp                                        # noqa: E402

FAILS = []


def check(name, ok, detail=''):
    print(f"{'PASS' if ok else 'FAIL'}  {name}" + (f'  ({detail})' if detail else ''))
    if not ok:
        FAILS.append(name)


def main():
    model = atsp.SpeakerModel()
    chain = model.chain

    # 1. analytic response vs AmpChain.response on a sweep -------------------
    freqs = np.geomspace(20, 20000, 300)
    w = 2 * np.pi * freqs / atsp.SR
    bus = [model._sos_mag2(chain.bus_sos[b], w) if len(chain.bus_sos[b]) else np.ones(len(w))
           for b in range(8)]
    Href = chain.response(freqs, include_delay=False)
    worst = 0.0
    for o in range(16):
        s = model.src[o]
        if s < 0:
            continue                                  # 3D pair silent under row 1: response() returns 0 too
        m2 = bus[s] * chain.pair_a[s] ** 2 * chain.output_pair_a[chain.route[o]] ** 2 * chain.out_gain[o] ** 2
        if len(chain.out_sos[o]):
            m2 *= model._sos_mag2(chain.out_sos[o], w)
        for bank in chain.post_eq_sos:
            rec = bank[o]
            if len(rec) and not np.array_equal(rec[:, :3], rec[:, 3:]):
                m2 *= model._sos_mag2(rec, w)
        for i in range(6):
            got = np.sqrt(m2) * chain.M[s, i]
            ref = np.abs(Href[o, i])
            if ref.max() == 0:
                continue
            worst = max(worst, float(np.abs(20 * np.log10(np.maximum(got, 1e-30) / np.maximum(ref, 1e-30))).max()))
    check('analytic |H| equals AmpChain.response on a 20 Hz-20 kHz sweep', worst < 1e-6, f'max {worst:.2e} dB')

    # 2. tone landing vs the time-domain model -------------------------------
    # 0.5 s at 48 kHz -> 2 Hz bins; every tone sits exactly on a bin.  The
    # adapter's band energy must equal the rendered steady-state amplitude on
    # ALL 16 circuits (in-set, -99 dB floor leakage, and the silent 3D pair),
    # and the circuits that carry the tone must be exactly the matrix set.
    n = 24000
    cases = [(0, 250.0), (1, 250.0), (2, 1000.0), (3, 64.0), (4, 250.0), (5, 250.0)]
    name_of = ('L', 'R', 'C', 'LFE', 'Ls', 'Rs')
    for ch, f in cases:
        if ch == 3:
            n = 96000                       # the sub path's bass EQ rings ~100 ms; give it 1 s of tail
        t = np.arange(n)
        x = np.zeros((n, 6))
        x[:, ch] = 0.1 * np.sin(2 * np.pi * f * t / atsp.SR)
        out = chain.process(x, capture_stages=False)['out']       # verified time-domain render
        rms = np.sqrt(np.mean(out[n // 2:] ** 2, axis=0))
        pred = model.circuit_band_power(x)
        band = pred[next(b for b in atsp.BAND_NAMES
                         if atsp.band_lo_hi(b)[0] <= f < atsp.band_lo_hi(b)[1])]
        dev = float(np.abs(np.sqrt(band / n) - rms).max())
        tol = 1e-6 * rms.max() + 1e-9
        fed_buses = [b for b in range(8) if chain.M[b, ch] > 1e-3]
        expect_set = {o for o in range(16) if model.src[o] in fed_buses}
        carried = {o for o in range(16) if rms[o] > 1e-4 * rms.max()}
        check(f'{name_of[ch]} tone at {f:.0f} Hz lands only on its matrix circuits, at the adapter level',
              dev < tol and carried == expect_set,
              f'circuits {sorted(expect_set)} max amplitude dev {dev:.2e} (tol {tol:.1e})')

    # 3. matrix vs the documented bank-1 table -------------------------------
    doc_db = [[-2, -100, -6, -100, -100, -100], [-100, -2, -6, -100, -100, -100],
              [-8, -8, -3, -100, -100, -100], [-8, -8, -10, 3, -14, -14],
              [-3, -100, -100, -100, 6, -100], [-100, -3, -100, -100, -100, 6],
              [-3, -100, -100, -100, 9, -100], [-100, -3, -100, -100, -100, 9]]
    worst_m = 0.0
    for b in range(8):
        for i in range(6):
            want = 10 ** (max(doc_db[b][i], -99) / 20)      # the writer clamps -100 to -99 dB
            worst_m = max(worst_m, abs(chain.M[b, i] - want) / want)
    check('matrix equals the documented bank-1 table (dB, -99 floor)', worst_m < 1e-6, f'rel {worst_m:.2e}')

    # 4. factorization + band slicing guard: the adapter's bus-mix-then-filter
    #    band sum must equal the direct definition sum_f |H X|^2 per circuit,
    #    with H straight from AmpChain.response (cross-input terms included).
    t = np.arange(n)
    x = np.zeros((n, 6))
    x[:, 0] = 0.05 * np.sin(2 * np.pi * 7000 * t / atsp.SR) + 0.05 * np.sin(2 * np.pi * 300 * t / atsp.SR)
    x[:, 4] = 0.05 * np.sin(2 * np.pi * 120 * t / atsp.SR)
    per = model.circuit_band_power(x)
    freqs_full = np.fft.rfftfreq(n, 1 / atsp.SR)
    sel = np.where((freqs_full >= 40) & (freqs_full < 16000))[0]
    H = chain.response(freqs_full[sel], include_delay=False)      # 16 x 6 x nb
    Xs = np.fft.rfft(x, axis=0)[sel]                              # nb x 6
    worst_s = 0.0
    for o in range(16):
        y = np.einsum('if,fi->f', H[o], Xs)               # per-bin sum_i H[o,i,f] X_i(f)
        exact = (2.0 / n) * float((np.abs(y) ** 2).sum())
        total = sum(per[b][o] for b in atsp.BAND_NAMES)
        worst_s = max(worst_s, abs(total - exact) / max(exact, 1e-30))
    check('summed band power equals sum_f |H X|^2 per circuit (40 Hz-16 kHz)', worst_s < 1e-6, f'rel {worst_s:.2e}')

    # 5. per-circuit able-band routing (rear doors vs C-pillar effects, front, centre)
    check('CIRCUIT_ABLE_IDX covers all 16 circuits; rear doors reach 16 kHz, effects stop at 5 kHz',
          len(atsp.CIRCUIT_ABLE_IDX) == 16
          and atsp.CIRCUIT_ABLE_IDX[8] == (2, 3, 4, 5, 6, 7)
          and atsp.CIRCUIT_ABLE_IDX[9] == (2, 3, 4, 5, 6, 7)
          and atsp.CIRCUIT_ABLE_IDX[6] == (2, 3, 4, 5)
          and atsp.CIRCUIT_ABLE_IDX[7] == (2, 3, 4, 5)
          and atsp.CIRCUIT_ABLE_IDX[2:6] == ((), (), (), ()),
          f'rear={atsp.ABLE_IDX["rear"]}')

    n_hf = 24000
    t_hf = np.arange(n_hf)
    # 5a. Rear 8 kHz & 12 kHz on Ls: rear doors (8, 9) counted in rear & total;
    #     C-pillar effects (6, 7) have small electrical leakage but are excluded.
    for f_hf, bname in ((8000.0, '5000-10000'), (12000.0, '10000-16000')):
        x_ls = np.zeros((n_hf, 6))
        x_ls[:, 4] = 0.1 * np.sin(2 * np.pi * f_hf * t_hf / atsp.SR)
        pc = model.circuit_band_power(x_ls)[bname]
        pg = model.group_band_power(x_ls)[bname]
        door_p = float(pc[8] + pc[9])
        eff_p = float(pc[6] + pc[7])
        rel_r = abs(pg['rear'] - door_p) / max(door_p, 1e-30)
        tot_want = float(pc[0] + pc[1] + pc[8] + pc[9] + pc[11])
        rel_t = abs(pg['total'] - tot_want) / max(tot_want, 1e-30)
        check(f'Ls {f_hf:.0f} Hz ({bname}): rear counts doors (8,9) and excludes effects (6,7)',
              door_p > 0 and eff_p > 0 and door_p > 10 * eff_p and rel_r < 1e-12 and rel_t < 1e-12,
              f'door={door_p:.3e} eff_unplayed={eff_p:.3e} rel_r={rel_r:.1e}')

    # 5b. Rear 1 kHz on Ls: both C-pillar effects (6, 7) and rear doors (8, 9) are able.
    x_ls1k = np.zeros((n_hf, 6))
    x_ls1k[:, 4] = 0.1 * np.sin(2 * np.pi * 1000.0 * t_hf / atsp.SR)
    pc_1k = model.circuit_band_power(x_ls1k)['1000-2500']
    pg_1k = model.group_band_power(x_ls1k)['1000-2500']
    want_1k = float(pc_1k[6] + pc_1k[7] + pc_1k[8] + pc_1k[9])
    check('Ls 1000 Hz (1000-2500): rear counts both effects (6,7) and doors (8,9)',
          pc_1k[7] > 0 and pc_1k[8] > 0 and abs(pg_1k['rear'] - want_1k) / want_1k < 1e-12,
          f'eff={pc_1k[6]+pc_1k[7]:.3e} door={pc_1k[8]+pc_1k[9]:.3e}')

    # 5c. Front & centre per-circuit driver splits (woofer vs door mid+tweeter; centre mid vs tweeter).
    x_fc = np.zeros((n_hf, 6))
    x_fc[:, 0] = 0.1 * np.sin(2 * np.pi * 100.0 * t_hf / atsp.SR) + 0.1 * np.sin(2 * np.pi * 8000.0 * t_hf / atsp.SR)
    x_fc[:, 2] = 0.1 * np.sin(2 * np.pi * 1000.0 * t_hf / atsp.SR) + 0.1 * np.sin(2 * np.pi * 8000.0 * t_hf / atsp.SR)
    pc_fc = model.circuit_band_power(x_fc)
    pg_fc = model.group_band_power(x_fc)
    ok_split = (
        abs(pg_fc['80-160']['front'] - (pc_fc['80-160'][12] + pc_fc['80-160'][13])) < 1e-12
        and abs(pg_fc['5000-10000']['front'] - (pc_fc['5000-10000'][0] + pc_fc['5000-10000'][1])) < 1e-12
        and abs(pg_fc['1000-2500']['centre'] - pc_fc['1000-2500'][10]) < 1e-12
        and abs(pg_fc['5000-10000']['centre'] - pc_fc['5000-10000'][11]) < 1e-12
    )
    check('front and centre bands count only the circuits whose drivers cover that band', ok_split)

    # 6. the derived centre: bus 2 must be fed from L + R more than from C, and
    #    C must spill into the door circuits (bus 0/1), or a moved voice could
    #    lose front-stage level.  Documented bank-1 values: -8 dB per L/R,
    #    -3 dB for C on bus 2; -6 dB C spill on bus 0/1.
    lr_into_centre = chain.M[2, 0] + chain.M[2, 1]         # 2 x 0.3981 = 0.7962
    c_into_centre = chain.M[2, 2]                          # 0.7079
    check('centre bus is derived from L + R more than from C (the moved voice keeps its centre drive)',
          lr_into_centre > c_into_centre and chain.M[0, 2] > 0.0,
          f'bus2: L+R {lr_into_centre:.4f} vs C {c_into_centre:.4f}; C spill on bus0 {chain.M[0, 2]:.4f}')

    # 7. phantom-vs-moved front-stage power on third-octave probes: the move
    #    must keep the zone (front + centre) power for every realistic share w.
    probes = ((250.0, '160-400'), (500.0, '400-1000'), (1000.0, '1000-2500'),
              (3150.0, '2500-5000'), (6300.0, '5000-10000'))
    n_p = 24000
    t_p = np.arange(n_p)
    worst_lo, worst_hi, worst_band = 99.0, -99.0, ''
    for f_p, band_p in probes:
        x_ph = np.zeros((n_p, 6))
        x_ph[:, 0] = x_ph[:, 1] = 0.1 * np.sin(2 * np.pi * f_p * t_p / atsp.SR)
        g_ph = model.group_band_power(x_ph)[band_p]['zone']
        for w_mv in (0.5, 1.0):
            x_mv = np.zeros((n_p, 6))
            g_mv = np.sqrt(2 * w_mv * (2 - w_mv))
            x_mv[:, 0] = x_mv[:, 1] = (1 - w_mv) * 0.1 * np.sin(2 * np.pi * f_p * t_p / atsp.SR)
            x_mv[:, 2] = g_mv * 0.1 * np.sin(2 * np.pi * f_p * t_p / atsp.SR)
            mv = model.group_band_power(x_mv)[band_p]['zone']
            d = 10 * np.log10(max(mv, 1e-300) / max(g_ph, 1e-300))
            if d < worst_lo:
                worst_lo, worst_band = d, f'{f_p:.0f} Hz w={w_mv}'
            worst_hi = max(worst_hi, d)
    check('moving a centred tone to C keeps front-stage (zone) power within [-1.5, +3.5] dB of phantom',
          -1.5 <= worst_lo and worst_hi <= 3.5,
          f'worst {worst_lo:.2f} dB ({worst_band}), best {worst_hi:.2f} dB')

    print('FAIL:', FAILS if FAILS else 'none', '->', 'ALL PASS' if not FAILS else f'{len(FAILS)} FAILED')
    sys.exit(1 if FAILS else 0)


if __name__ == '__main__':
    main()
