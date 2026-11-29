#!/usr/bin/env python3
"""Render the proposed J525 5.1.2 profile on the host.

Input: 48 kHz PCM already ordered L R C LFE Ls Rs TopFrontL TopFrontR.
Output: 16 electrical signals in J525 config order (ODIS 1..16).
The first six inputs use the recovered profile-0 5.1 bed and processing-off
row. The last pair replaces the muted first-mixer Height feeds at unity.
This models the desired DSP routing; it does not simulate APAC or MOST.
"""
import argparse
from pathlib import Path

import numpy as np
import soundfile as sf

from amp_dsp_chain import AmpChain, SR


def render_discrete_5_1_2(pcm):
    if pcm.ndim != 2 or pcm.shape[1] != 8 or not np.isfinite(pcm).all():
        raise ValueError('Expected eight finite PCM channels in declared 5.1.2 order')
    chain = AmpChain(row=0)
    height_inputs = np.zeros((len(pcm), 10))
    height_inputs[:, 8:10] = pcm[:, 6:8]
    # The custom route supplies the discrete pair in place of synthesized B6/B7.
    # Only these two mixer coefficients differ from the processing-off row.
    chain.pair_b[8:10] = 1.0
    return chain.process(pcm[:, :6], first_b=height_inputs, capture_stages=False)['out']


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('input', type=Path)
    parser.add_argument('output', type=Path, help='16-channel float WAV')
    args = parser.parse_args()
    if args.input.resolve() == args.output.resolve():
        parser.error('Input and output must be different files')
    pcm, rate = sf.read(args.input, always_2d=True)
    if rate != SR:
        parser.error(f'Expected {SR} Hz input, received {rate} Hz')
    if pcm.shape[1] != 8:
        parser.error('Expected eight input channels in declared 5.1.2 order')
    output = render_discrete_5_1_2(pcm)
    sf.write(args.output, output, SR, format='WAV', subtype='FLOAT')


if __name__ == '__main__':
    main()
