#!/usr/bin/env python3
"""Take a six-channel render to the amplifier's 16 output circuits, cheaply.

The J525's static A path (profile 0, bank 1, pair-gain row 1, B = 0, C4D17
identity) is linear and time-invariant, so the band power that reaches a
circuit is the band sum of |H_circuit,input(f)|^2 over the mixed-bus spectrum
of the render.  Delays only rotate phase and cannot change power, so they are
dropped; everything else mirrors amp_dsp_chain.AmpChain.process stage for
stage: 8x8 input matrix -> per-bus EQ -> first pair mixer A gains (row 1) ->
10->16 selector (split x route) -> second pair mixer A gains -> packed output
EQ -> post EQ banks -> output gain.  test_amp_at_speakers.py checks this
against AmpChain.process itself.

Included / left out (the honest list):
  included: input matrix, bus EQ, pair-mixer A gains, selectors, output EQ,
            post EQ, output gain;
  left out: both pair-mixer B inputs (bank-1 row 1 stores B = 0; live state
            unknown), complex block 0xC4D17 (identity hypothesis), the
            level-selected upstream input EQ bank (volume/tone dependent,
            live bank unknown), C4B59/C4DDA gains and C4E9A/C4ED3 limiters
            (runtime scenario), roof-microphone noise compensation (the C4D17
            aux path) and every acoustic transfer (none is measured).
Under row 1 the bus 8/9 A gains are -100 dB, so the "3D pair" circuits 2-5
(upper A-pillar R220/R221, dash side R276/R277) are fed nothing in this
hypothesis; that group is reported as unfed, never as a 0 dB ratio.

Driver circuits and usable bands: docs/audio/SPEAKER_REFERENCE.md first (which
reconciles [owner] first-hand S5 Sportback PR 9VS hardware, [car] Audi CFD No.
45 / J525_WIRING_AND_SPEAKERS.md, [wb] B9 S4 B&O speaker data.xlsx as evidence
of driver ranges/positions only, never filter coefficients, and [amp] the static
A-path model).  Able bands are assigned PER CIRCUIT (not uniformly across a
report group), up to the audit ceiling of 16 kHz:
  0, 1   front door mid (R103/R104, 150-4500 Hz [wb]) + lower A-pillar 1" dome
         tweeter (R20/R22, 8W0 035 399 A, TT=1/HT=1 [car]) in parallel ->
         160-16000 Hz (2-12 kHz overview [wb], "8-12.5 kHz" dash sheet [wb],
         +1.6 dB amp EQ to 16 kHz [amp]: certain 8-12.5 kHz, nominal 4.5-8 kHz
         and >12.5 kHz per SPEAKER_REFERENCE.md)
  2..5   3D pair (R220/R221, R276/R277) -> unfed under row 1 (B = 0)
  6, 7   C-pillar effect (R210/R209, 8W8 035 454 4" cone, TT=1/HT=0, no
         tweeter [car][owner]) -> 250-4500 Hz (120-5000 Hz saloon deck [wb];
         amp passband ~250-4000 Hz, -2.9 dB at 4.5 kHz, -13.3 dB at 8 kHz
         [amp]), counted in 160-5000 Hz and excluded above 5 kHz
  8, 9   rear door woofer (R15/R17, "Stock Woofer 5.25in, 160-5000" on sheet
         "Rear door"!B17:E17 [wb], amp HP 100 Hz [car]) + door-handle height,
         forward-aimed 1" tweeter (R14/R16, 8W5 035 399 A, TT=1/HT=1 [car],
         aimed straight at the front occupants' outer ears [owner], shown high
         beside the front seatback in cutaway xl/media/image5.png [wb], "Stock
         Tweeter 1in, 2k-20K, twist lock soft dome with filter capacitor" on
         "Rear door"!B18:G18 [wb]; "System overview"!D10 is #REF!, which misled
         round 1 into using D9's 160-5000 woofer range for the whole rear) ->
         160-16000 Hz (upper edge 16 kHz = audit top, matching circuits 0/1;
         amp EQ runs to 16 kHz with +3.6 dB at 8 kHz and +3.8 dB at 16 kHz;
         same 2-8 kHz / >12.5 kHz nominal dome caveat as R20/R22)
  10     centre 4" mid (R208, same 4" cone as door mid [wb]; 6 kHz split [car])
         -> 160-5000 Hz
  11     centre 1" tweeter (R219, "3K-20k ?" [wb]; fed above the 6 kHz digital
         split [car], -8.8 dB vs front tweeters' +3.8 dB [amp]) -> 5000-16000 Hz
  12, 13 front door woofer (R21/R23, 58-260 Hz [wb], amp HP 62 / LP 240 [car])
         -> 40-400 Hz
  14, 15 sub windings 1 & 2 (R211, 30-90 Hz saloon or 53-90 Hz spare-wheel box
         [wb], amp passband ~34-63 Hz, LP 66 / HP 33 [car][amp]) -> 40-80 Hz
A band counts for a circuit when that circuit's driver(s) can play a real part
of it; partially covered or nominal bands are listed in PARTIAL as report context.
"""
import os
import sys

import numpy as np

_VC = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'soundamp-virtual-cabin')

SR = 48000
BANDS = ((40, 80), (80, 160), (160, 400), (400, 1000), (1000, 2500),
         (2500, 5000), (5000, 10000), (10000, 16000))
BAND_NAMES = tuple(f'{lo}-{hi}' for lo, hi in BANDS)
# Report groups; 'front', 'zone' and 'total' are the gated invariants, the rest report only.
GROUPS = ('front', 'centre', 'rear', 'sub', 'total')
# Circuit (v850 config order) -> report group; None = unfed/silent in row 1.
CIRCUIT_GROUPS = ('front', 'front', None, None, None, None,
                  'rear', 'rear', 'rear', 'rear', 'centre', 'centre',
                  'front', 'front', 'sub', 'sub')
CIRCUIT_NAMES = ('FL door mid+tweeter', 'FR door mid+tweeter', 'R221 3D A-pillar R',
                 'R220 3D A-pillar L', 'R276 dash L', 'R277 dash R',
                 'R210 effect R', 'R209 effect L', 'rear L door', 'rear R door',
                 'centre mid', 'centre tweeter', 'FL door woofer', 'FR door woofer',
                 'sub winding 1', 'sub winding 2')
# Able band indices (into BANDS) per output circuit 0..15.  Circuits 2-5 are
# silent under bank-1 row 1 (B = 0) so they carry no bands.
CIRCUIT_ABLE_IDX = (
    (2, 3, 4, 5, 6, 7),    # 0  FL door mid+tweeter: 160-16000 Hz (R103 + R20 1" dome)
    (2, 3, 4, 5, 6, 7),    # 1  FR door mid+tweeter: 160-16000 Hz (R104 + R22 1" dome)
    (),                    # 2  R221 3D A-pillar R: unfed (B = 0)
    (),                    # 3  R220 3D A-pillar L: unfed (B = 0)
    (),                    # 4  R276 dash L: unfed (B = 0)
    (),                    # 5  R277 dash R: unfed (B = 0)
    (2, 3, 4, 5),          # 6  R210 C-pillar effect R: 160-5000 Hz (~250-4500 Hz 4" cone, HT=0)
    (2, 3, 4, 5),          # 7  R209 C-pillar effect L: 160-5000 Hz (~250-4500 Hz 4" cone, HT=0)
    (2, 3, 4, 5, 6, 7),    # 8  RL door woofer+tweeter: 160-16000 Hz (R15 + R14 1" dome 2k-20k)
    (2, 3, 4, 5, 6, 7),    # 9  RR door woofer+tweeter: 160-16000 Hz (R17 + R16 1" dome 2k-20k)
    (2, 3, 4, 5),          # 10 R208 centre 4" mid: 160-5000 Hz (~200-4500 Hz cone; 6 kHz amp split)
    (6, 7),                # 11 R219 centre 1" tweeter: 5000-16000 Hz (above the 6 kHz amp split)
    (0, 1, 2),             # 12 R21 FL door woofer: 40-400 Hz (58-260 Hz; amp HP 62 / LP 240)
    (0, 1, 2),             # 13 R23 FR door woofer: 40-400 Hz (58-260 Hz; amp HP 62 / LP 240)
    (0,),                  # 14 R211 sub winding 1: 40-80 Hz (30-90 Hz; amp HP 33 / LP 66)
    (0,),                  # 15 R211 sub winding 2: 40-80 Hz (30-90 Hz; amp HP 33 / LP 66)
)
# Union of able band indices per report group (derived from CIRCUIT_ABLE_IDX).
ABLE_IDX = {
    g: tuple(sorted({b for o in range(16) if CIRCUIT_GROUPS[o] == g for b in CIRCUIT_ABLE_IDX[o]}))
    for g in ('front', 'centre', 'rear', 'sub')
}
ABLE_IDX['total'] = tuple(sorted({b for g in ('front', 'centre', 'rear', 'sub') for b in ABLE_IDX[g]}))
PARTIAL = {
    ('front', '40-80'): 'woofer from 62 Hz (amp HP) / 58 Hz (driver)',
    ('front', '160-400'): 'woofer reaches 240-260 Hz; door mid from ~150 Hz',
    ('front', '2500-5000'): 'door mid to ~4.5 kHz; 1" tweeter nominal 2-8 kHz (SPEAKER_REFERENCE.md)',
    ('front', '5000-10000'): '1" tweeter certain from ~8 kHz, nominal 4.5-8 kHz (SPEAKER_REFERENCE.md)',
    ('front', '10000-16000'): '1" tweeter certain to 12.5 kHz, nominal above 12.5 kHz (SPEAKER_REFERENCE.md)',
    ('centre', '160-400'): 'measured together from 200 Hz',
    ('centre', '2500-5000'): 'centre 4" mid to ~4.5 kHz (amp split at 6 kHz)',
    ('centre', '5000-10000'): 'centre tweeter fed only above the 6 kHz amp split (-8.8 dB vs front)',
    ('rear', '160-400'): 'effect drivers from ~250 Hz (workbook saloon 120); rear doors from ~160 Hz',
    ('rear', '2500-5000'): 'effect drivers to ~4.5 kHz (no tweeter); rear door woofer to 5 kHz + tweeter nominal',
    ('rear', '5000-10000'): 'rear door tweeters R14/R16 only (effects R209/R210 excluded >4.5 kHz; dome certain >=8 kHz, nominal 5-8 kHz)',
    ('rear', '10000-16000'): 'rear door tweeters R14/R16 only (2-20 kHz in Rear door!E18; certain to 12.5 kHz, nominal >12.5 kHz)',
    ('sub', '40-80'): 'rolls off under 40 Hz (or 53 Hz spare-wheel box), LP 66 Hz digital',
}
# A group's OFF power below this is "nothing there"; such bands keep their
# reported ratio but cannot flag an invariant on rounding noise.
OFF_FLOOR = 1e-11


def band_lo_hi(name):
    lo, hi = name.split('-')
    return int(lo), int(hi)


class SpeakerModel:
    """One AmpChain + per-length band response cache; build once, reuse."""

    def __init__(self):
        sys.path.insert(0, os.path.abspath(_VC))
        from amp_dsp_chain import AmpChain                    # verified electronic model
        self.chain = chain = AmpChain()
        # Each circuit's bus source must equal split[route], the selection
        # process() performs; if the binding audit changes, fail loudly.
        self.src = [chain.split[chain.route[o]] if chain.split[chain.route[o]] < 8 else -1
                    for o in range(16)]
        for o, s in enumerate(self.src):
            want = chain.out_src[o]
            if s != (want if want < 8 else -1):
                raise ValueError(f'circuit {o} source {s} != audited out_src {want}; re-audit')
        # circuit indices per (group, band index) for fast aggregation
        self._agg = []
        for bi, band in enumerate(BANDS):
            per_group = {}
            for g in GROUPS[:-1]:
                per_group[g] = [o for o in range(16)
                                if CIRCUIT_GROUPS[o] == g and bi in CIRCUIT_ABLE_IDX[o]]
            per_group['total'] = [o for o in range(16)
                                  if CIRCUIT_GROUPS[o] and bi in CIRCUIT_ABLE_IDX[o]]
            self._agg.append(per_group)
        for bi, band in enumerate(BANDS):                     # an empty group would read as a fake 0 dB
            for g in GROUPS:
                if g == 'total' or bi in ABLE_IDX[g]:
                    if not self._agg[bi][g]:
                        raise ValueError(f'group {g} has no able circuit in band {band}; fix CIRCUIT_ABLE_IDX')
        self.cache = {}                                       # n -> list of (i0, i1, W 16 x nb float32)

    def _sos_mag2(self, sos, w):
        """|H|^2 of normalized SOS rows at digital radians w (= sosfreqz math)."""
        ez = np.exp(-1j * w)
        ez2 = ez * ez
        h = np.ones(len(w), dtype=np.complex128)
        for b0, b1, b2, _a0, a1, a2 in sos:
            h *= (b0 + b1 * ez + b2 * ez2) / (1 + a1 * ez + a2 * ez2)
        return np.abs(h) ** 2

    def _bands_for(self, n):
        entry = self.cache.get(n)
        if entry is not None:
            return entry
        chain = self.chain
        freqs = np.fft.rfftfreq(n, 1 / SR)
        out = []
        for lo, hi in BANDS:
            i0 = int(np.searchsorted(freqs, lo, 'left'))
            i1 = int(np.searchsorted(freqs, hi, 'left'))
            w = 2 * np.pi * freqs[i0:i1] / SR
            bus = [self._sos_mag2(chain.bus_sos[b], w) if len(chain.bus_sos[b]) else np.ones(i1 - i0)
                   for b in range(8)]
            mag2 = np.zeros((16, i1 - i0), dtype=np.float64)
            for o in range(16):
                s = self.src[o]
                if s < 0:
                    continue                                  # bus 8/9: A mute, B assumed silent
                m2 = bus[s] * chain.pair_a[s] ** 2 * chain.output_pair_a[chain.route[o]] ** 2 * chain.out_gain[o] ** 2
                if len(chain.out_sos[o]):
                    m2 *= self._sos_mag2(chain.out_sos[o], w)
                for bank in chain.post_eq_sos:                # as process(): skip empty and exact-unity
                    rec = bank[o]
                    if len(rec) and not np.array_equal(rec[:, :3], rec[:, 3:]):
                        m2 *= self._sos_mag2(rec, w)
                mag2[o] = m2
            out.append((i0, i1, mag2.astype(np.float32)))
        self.cache[n] = out
        return out

    def circuit_band_power(self, x6):
        """frames x 6 (L R C LFE Ls Rs) -> {band_name: 16 circuit powers}.

        Power unit is the signal's band energy (Parseval: (2/n) * sum |Y|^2,
        valid because no band touches DC or Nyquist), so ON and OFF are
        directly comparable and dropping the delays is exact.
        """
        x6 = np.asarray(x6, dtype=np.float64)
        n = len(x6)
        X = np.fft.rfft(x6, axis=0)
        Mt = self.chain.M.T                                   # inputs x buses
        powers = {}
        for (lo, hi), (i0, i1, mag2) in zip(BANDS, self._bands_for(n)):
            u = X[i0:i1] @ Mt                                 # mixed bus spectra, nb x 8
            u2 = u.real ** 2 + u.imag ** 2
            p = np.zeros(16)
            for o in range(16):
                s = self.src[o]
                if s >= 0:
                    p[o] = float(mag2[o] @ u2[:, s])
            powers[f'{lo}-{hi}'] = p * (2.0 / n)
        return powers

    def group_band_power(self, x6):
        """Aggregated to the report groups; {'<lo>-<hi>': {group: power}}.

        'zone' is the front stage as the listener gets it: front and centre
        circuits together (disjoint circuit sets, so the powers just add).  It
        is what the audit gates the moved lead vocal against - 'front' alone
        reads a voice that moved to C as a front loss."""
        per_circuit = self.circuit_band_power(x6)
        out = {}
        for bi, band in enumerate(BANDS):
            p = per_circuit[f'{band[0]}-{band[1]}']
            g = {grp: sum(p[o] for o in self._agg[bi][grp]) for grp in GROUPS}
            g['zone'] = g['front'] + g['centre']
            out[f'{band[0]}-{band[1]}'] = g
        return out
