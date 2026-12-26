#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Convert an rtl-sdr style .cu8 IQ recording to raw Airspy USB data.

Lets recordings made with other tools be replayed through the firmware's
decoder on a PC:

    tools/iq_to_airspy.py g018_912.6M_1000k.cu8 1000000 out.raw
    build-host/decode_file out.raw

Needs numpy and scipy.
"""
import argparse
from fractions import Fraction

import numpy as np
from scipy.signal import resample_poly


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("input")
    ap.add_argument("rate", type=float, help="sample rate of the recording in Hz")
    ap.add_argument("output")
    ap.add_argument("--adc-rate", type=int, default=6_000_000)
    ap.add_argument("--peak", type=float, default=1200, help="peak amplitude in ADC counts")
    ap.add_argument("--offset", type=float, default=0, help="extra frequency offset in Hz")
    args = ap.parse_args()

    raw = np.fromfile(args.input, dtype=np.uint8).astype(np.float32) - 127.5
    iq = raw[0::2] + 1j * raw[1::2]
    ratio = Fraction(args.adc_rate / args.rate).limit_denominator(10000)
    iq = resample_poly(iq, ratio.numerator, ratio.denominator)

    # Place the recording at the centre of the Airspy's real-valued band.
    n = np.arange(len(iq))
    real = (iq * np.exp(2j * np.pi * (0.25 + args.offset / args.adc_rate) * n)).real
    real *= args.peak / np.abs(real).max()
    s = np.clip(np.rint(real + 2048), 0, 4095).astype(np.uint32)
    s = s[: len(s) // 8 * 8].reshape(-1, 8).T

    words = np.empty((s.shape[1], 3), dtype="<u4")
    words[:, 0] = s[0] << 20 | s[1] << 8 | s[2] >> 4
    words[:, 1] = (s[2] & 0xF) << 28 | s[3] << 16 | s[4] << 4 | s[5] >> 8
    words[:, 2] = (s[5] & 0xFF) << 24 | s[6] << 12 | s[7]
    words.tofile(args.output)


if __name__ == "__main__":
    main()
