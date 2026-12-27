#!/usr/bin/env python3
"""Pure-NumPy J525 (8W0035465 SW0420) electronic model for stock 5.1 and patched 5.1.2.

Mirrors AmpChain (amp_dsp_chain.py) and tools/patch_amp_512_swup.py stage-for-stage
without requiring SciPy, so host audits and cabin-decomposition tools run on stdlib + NumPy.

Modelled stages (linear frequency domain, float64):
  - 8x8 input matrix (stock bank 1 or Cave-2 crosstalk-free patched 5.1.2 matrix)
  - Two pre-EQ 8-bus delay vectors (C4AF7 + C4B0F) and patched +1719 sample delay on ch6/ch7
  - Per-bus EQ (input_bus_eq_packed_inferred)
  - First 20/10 pair mixer (row 1 for stock 5.1, row 0 + Bank-2 Height gain for patched 5.1.2)
  - 10->16 selector + second 32/16 pair mixer A gains + normal route selector
  - Packed output EQ + two post-output EQ banks + output delay + output gain

Explicitly NOT modelled (flagged in metadata):
  - Nonlinear limiters (C4E9A / C4ED3), adaptive C4D17 (identity hypothesis),
    upstream volume/tone/loudness bank (C4AB7 is flattened to 0 dB in patched 5.1.2),
    and B-processor synthesis (bypassed for discrete heights in patched 5.1.2).
"""
from __future__ import annotations

import json
from pathlib import Path
import numpy as np

SR = 48000
ROOT = Path(__file__).resolve().parents[2]
AUDIT_CANDIDATES = (
    ROOT / 'output/r2/soundamp/output_binding_audit.json',
    ROOT / 'assets/soundamp/output_binding_audit.json',
)

CH_51 = ('L', 'R', 'C', 'LFE', 'Ls', 'Rs')
CH_512 = ('L', 'R', 'C', 'LFE', 'Ls', 'Rs', 'TFL', 'TFR')

# Patched J525 5.1.2 C4A54 input delay added to ch6/ch7 (TFL/TFR) when bypassing first_b.
PATCHED_512_HEIGHT_DELAY_SAMPLES = 1719

# Height level presets in patched J525 Bank 2 (outer_api18_writer hook):
#   Off = -100 dB (muted), Low = 0 dB, Med = +3 dB, High = +6 dB.
HEIGHT_PRESETS_DB = {
    'off': -100.0,
    'low': 0.0,
    'med': 3.0,
    'high': 6.0,
}

# Physical speaker groups per v850_config_index (0..15), matching SPEAKER_REFERENCE.md.
CIRCUIT_GROUPS_512 = (
    'front', 'front',                   # 0, 1: FL/FR door mid + lower A-pillar tweeter
    'height', 'height',                 # 2, 3: R221/R220 upper A-pillar tweeter
    'height', 'height',                 # 4, 5: R276/R277 dash-side mid
    'rear', 'rear',                     # 6, 7: R210/R209 C-pillar effect
    'rear', 'rear',                     # 8, 9: RL/RR door woofer + tweeter
    'centre', 'centre',                 # 10, 11: R208 centre mid, R219 centre tweeter
    'front', 'front',                   # 12, 13: R21/R23 front door woofer
    'sub', 'sub',                       # 14, 15: R211 sub coil 1 & 2
)


def default_audit_path() -> Path:
    for p in AUDIT_CANDIDATES:
        if p.exists():
            return p
    raise FileNotFoundError(f'output_binding_audit.json not found in {AUDIT_CANDIDATES}')


def db_to_lin(db_val: float) -> float:
    return 0.0 if db_val <= -100.0 else float(10.0 ** (db_val / 20.0))


def design_to_sos(rec: dict, zeta: list[float]) -> np.ndarray:
    """Exact V850 0xA96C8 / 0xABF7C biquad design record -> [b0, b1, b2, 1, a1, a2]."""
    t = int(rec['type_code'])
    if t == 0:
        return np.array([1.0, 0.0, 0.0, 1.0, 0.0, 0.0], dtype=np.float64)
    K = float(rec['cot_value'])
    G = float(rec.get('gain_linear', 10.0 ** (rec['gain_tenths_db'] / 200.0)))
    q = int(rec['q_code'])
    if t == 1:
        P = 10.0 if q == 0 else 10.0 / q
        if rec['gain_tenths_db'] >= 0:
            b = [K * K + G * K * P + 1.0, 2.0 * (1.0 - K * K), K * K - G * K * P + 1.0]
            a = [K * K + K * P + 1.0, 2.0 * (1.0 - K * K), K * K - K * P + 1.0]
        else:
            b = [K * K + K * P + 1.0, 2.0 * (1.0 - K * K), K * K - K * P + 1.0]
            a = [K * K + K * P / G + 1.0, 2.0 * (1.0 - K * K), K * K - K * P / G + 1.0]
    elif t in (2, 4, 6):
        b, a = [1.0, 1.0, 0.0], [K + 1.0, 1.0 - K, 0.0]
    elif t in (14, 16, 18):
        b, a = [K, -K, 0.0], [K + 1.0, 1.0 - K, 0.0]
    elif t == 3 or 5 <= t <= 13 or t == 15 or 17 <= t <= 25:
        P = (10.0 if q == 0 else q / 10.0) if t in (3, 15) else float(zeta[t if t < 14 else t - 12])
        a = [K * K + 2.0 * K * P + 1.0, 2.0 * (1.0 - K * K), K * K - 2.0 * K * P + 1.0]
        b = [1.0, 2.0, 1.0] if t <= 13 else [K * K, -2.0 * K * K, K * K]
    elif t == 26:
        if G >= 1.0:
            b, a = [K + G, G - K, 0.0], [K + 1.0, 1.0 - K, 0.0]
        else:
            b, a = [K + 1.0, 1.0 - K, 0.0], [K + 1.0 / G, 1.0 / G - K, 0.0]
    elif t == 27:
        if G >= 1.0:
            b, a = [G * K + 1.0, 1.0 - G * K, 0.0], [K + 1.0, 1.0 - K, 0.0]
        else:
            b, a = [K + 1.0, 1.0 - K, 0.0], [K / G + 1.0, 1.0 - K / G, 0.0]
    elif t == 28:
        P = 10.0 if q == 0 else 10.0 / q
        b = [K * K - K * P + 1.0, 2.0 * (1.0 - K * K), K * K + K * P + 1.0]
        a = [K * K + K * P + 1.0, 2.0 * (1.0 - K * K), K * K - K * P + 1.0]
    else:
        raise ValueError(f'Unsupported V850 biquad type_code={t}')
    b_arr = np.asarray(b, dtype=np.float64) / a[0]
    a_arr = np.asarray(a, dtype=np.float64) / a[0]
    return np.concatenate([b_arr, a_arr])


def sos_of(records: list[dict], zeta: list[float]) -> np.ndarray:
    if not records:
        return np.zeros((0, 6), dtype=np.float64)
    return np.asarray([design_to_sos(r, zeta) for r in records], dtype=np.float64)


def sos_freqz(sos: np.ndarray, freqs_hz: np.ndarray, sr: int = SR) -> np.ndarray:
    """Exact complex frequency response of second-order sections on freqs_hz."""
    f = np.asarray(freqs_hz, dtype=np.float64)
    H = np.ones(f.shape, dtype=np.complex128)
    if len(sos) == 0:
        return H
    w = 2.0 * np.pi * f / float(sr)
    z1 = np.exp(-1j * w)
    z2 = z1 * z1
    for b0, b1, b2, a0, a1, a2 in sos:
        H *= (b0 + b1 * z1 + b2 * z2) / (a0 + a1 * z1 + a2 * z2)
    return H


class J525ElectronicModel:
    """Linear frequency-domain model of stock 5.1 or Cave-2 patched 5.1.2 J525."""

    def __init__(
        self,
        mode: str = 'patched_512',
        *,
        height_db: float = 0.0,
        audit_path: Path | None = None,
    ):
        if mode not in ('stock_51', 'patched_512'):
            raise ValueError(f'mode must be stock_51 or patched_512, got {mode!r}')
        self.mode = mode
        self.height_db = float(height_db)
        self.audit_path = Path(audit_path) if audit_path is not None else default_audit_path()
        d = json.loads(self.audit_path.read_text())
        k = d['known_electronic_stages']
        if k.get('version') != 2 or k.get('input_matrix', {}).get('order') != 'output_rows_input_columns':
            raise ValueError('output_binding_audit.json missing known_electronic_stages v2')

        self.source_sha256 = d['source_sha256']
        self.profile = int(d['profile'])
        self.zeta = [float(z) for z in k['zeta_table']]

        M = np.asarray(k['input_matrix']['linear'], dtype=np.float64)[:, :6].copy()
        if mode == 'patched_512':
            floor = 10.0 ** (-99.0 / 20.0)
            # Cave-2 matrix patch: out <= 2 mutes in != out; out == 3 (Bus_LFE) untouched; out >= 4 mutes L/R
            for out_bus in range(8):
                if out_bus <= 2:
                    for inp in range(6):
                        if inp != out_bus:
                            M[out_bus, inp] = floor
                elif out_bus >= 4:
                    M[out_bus, 0] = floor
                    M[out_bus, 1] = floor
        self.M = M

        self.pre_delays = [np.asarray(v['samples'], dtype=int) for v in k['pre_eq_delays']]
        self.bus_delay = self.pre_delays[0] + self.pre_delays[1]
        self.bus_sos = [sos_of(b, self.zeta) for b in d['input_bus_eq_packed_inferred']]

        row = 0 if mode == 'patched_512' else 1
        self.row = row
        g = d['ten_bus_pair_gain_rows_db'][row]
        self.pair_a = np.array([db_to_lin(g[2 * j]) for j in range(10)], dtype=np.float64)
        self.pair_b = np.zeros(10, dtype=np.float64)
        if mode == 'patched_512':
            h_lin = db_to_lin(self.height_db)
            self.pair_b[8] = h_lin
            self.pair_b[9] = h_lin

        self.split = list(d['split_modes'][0])
        self.route = list(d['normal_route'])
        self.output_pair_a = np.asarray(k['output_pair_mixer']['a_linear'], dtype=np.float64)
        self.ch = sorted(d['channels'], key=lambda c: c['v850_config_index'])
        self.out_sos = [sos_of(c['packed_eq_records'], self.zeta) for c in self.ch]
        self.out_src = [int(c['ten_bus_source_modes'][0]) for c in self.ch]
        self.out_delay = np.array([int(c['delay_raw_samples_candidate']) for c in self.ch], dtype=int)
        self.out_gain = np.array([db_to_lin(float(c['gain_db'])) for c in self.ch], dtype=np.float64)

        self.post_eq_sos = []
        for v in k['post_output_eq']:
            counts = v['counts_config_order']
            order = v['packed_source_record_order']
            packed = [v['records'][i] for i in order]
            cursor = 0
            per_cfg = [None] * 16
            for cfg in d['sharc_slot_to_v850_config']:
                n = counts[cfg]
                per_cfg[cfg] = sos_of(packed[cursor:cursor + n], self.zeta)
                cursor += n
            self.post_eq_sos.append(per_cfg)

        self.height_input_delay = PATCHED_512_HEIGHT_DELAY_SAMPLES if mode == 'patched_512' else 0
        self.circuit_delay_samples = np.array([
            int(self.bus_delay[src] + self.out_delay[o]) if src < 8
            else int(self.height_input_delay + self.out_delay[o])
            for o, src in enumerate(self.out_src)
        ], dtype=int)
        self.circuit_labels = [
            f"cfg{c['v850_config_index']:02d} {'+'.join(c['physical_candidate']['speaker_ids'])} "
            f"{c['physical_candidate']['description']}"
            for c in self.ch
        ]
        self.circuit_speakers = [tuple(c['physical_candidate']['speaker_ids']) for c in self.ch]

    @property
    def input_channels(self) -> tuple[str, ...]:
        return CH_512 if self.mode == 'patched_512' else CH_51

    def response(self, freqs_hz: np.ndarray, *, include_delay: bool = True) -> np.ndarray:
        """Complex transfer H[16_circuits, n_inputs, len(freqs)]."""
        f = np.asarray(freqs_hz, dtype=np.float64)
        n_in = len(self.input_channels)
        H_bus = np.zeros((10, n_in, len(f)), dtype=np.complex128)
        for b in range(8):
            Hb = sos_freqz(self.bus_sos[b], f)
            if include_delay:
                Hb = Hb * np.exp(-2j * np.pi * f * self.bus_delay[b] / SR)
            for inp in range(6):
                H_bus[b, inp] = self.M[b, inp] * Hb * self.pair_a[b]
        if self.mode == 'patched_512':
            d_h = np.exp(-2j * np.pi * f * self.height_input_delay / SR) if include_delay else 1.0
            # Bus 8 <- TFL (input 6), Bus 9 <- TFR (input 7)
            H_bus[8, 6] = self.pair_b[8] * d_h
            H_bus[9, 7] = self.pair_b[9] * d_h

        H = np.zeros((16, n_in, len(f)), dtype=np.complex128)
        for o in range(16):
            src = self.out_src[o]
            Ho = sos_freqz(self.out_sos[o], f)
            for bank in self.post_eq_sos:
                if len(bank[o]):
                    Ho = Ho * sos_freqz(bank[o], f)
            gain = self.output_pair_a[self.route[o]] * self.out_gain[o]
            if include_delay:
                Ho = Ho * np.exp(-2j * np.pi * f * self.out_delay[o] / SR)
            H[o] = H_bus[src] * (Ho * gain)[None, :]
        return H

    def primary_circuits_for_input(self, input_idx: int) -> list[int]:
        """Circuits with significant electrical drive from MOST input_idx."""
        H_ref = self.response(np.array([60.0, 200.0, 1000.0, 4000.0, 10000.0]), include_delay=False)
        mags = np.max(np.abs(H_ref[:, input_idx, :]), axis=1)
        peak = float(np.max(mags))
        if peak <= 1e-6:
            return []
        return [o for o in range(16) if mags[o] >= peak * 0.05]

    def electrical_power_response(self, freqs_hz: np.ndarray) -> np.ndarray:
        """Per-input incoherent electrical power sum across all 16 circuits: shape [n_in, len(f)]."""
        H = self.response(freqs_hz, include_delay=False)
        return np.sum(np.abs(H) ** 2, axis=0)

    def metadata(self) -> dict:
        return {
            'mode': self.mode,
            'height_db': self.height_db,
            'row': self.row,
            'profile': self.profile,
            'source_sha256': self.source_sha256,
            'input_channels': list(self.input_channels),
            'height_input_delay_samples': self.height_input_delay,
            'circuit_delay_samples': self.circuit_delay_samples.tolist(),
            'circuit_labels': self.circuit_labels,
            'circuit_groups': list(CIRCUIT_GROUPS_512),
        }
