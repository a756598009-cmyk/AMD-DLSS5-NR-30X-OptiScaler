#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Fails when one SPIR-V module converts to FP8 both with and without
# SaturatedToLargestFloat8NormalConversionEXT. The AMD compiler (LLPC, Windows
# driver) hoists the MODE.FP16_OVFL writes of such a kernel to the top of the
# block, so its saturating conversions can run with the bit off and give NaN.
# Based on j0nsh1n's finding that any mix on different values is exposed.
# Usage: fp8_mix_check.py <file.spv | folder> ...
import os, struct, sys

OP_TYPE_FLOAT, OP_TYPE_VECTOR, OP_TYPE_ARRAY, OP_DECORATE, OP_FCONVERT = 22, 23, 28, 71, 115
OP_TYPE_COOPMAT = 4456
DEC_SATURATED_FP8 = 4216

def check(path):
    data = open(path, 'rb').read()
    w = struct.unpack(f'<{len(data) // 4}I', data)
    fp8, sat, conv = set(), set(), []
    i = 5
    while i < len(w):
        n, op = w[i] >> 16, w[i] & 0xFFFF
        if op == OP_TYPE_FLOAT and w[i + 2] == 8:
            fp8.add(w[i + 1])
        elif op in (OP_TYPE_VECTOR, OP_TYPE_ARRAY, OP_TYPE_COOPMAT) and w[i + 2] in fp8:
            fp8.add(w[i + 1])
        elif op == OP_DECORATE and w[i + 2] == DEC_SATURATED_FP8:
            sat.add(w[i + 1])
        elif op == OP_FCONVERT:
            conv.append((w[i + 1], w[i + 2]))
        i += n or 1
    n_sat = sum(1 for t, r in conv if t in fp8 and r in sat)
    n_plain = sum(1 for t, r in conv if t in fp8 and r not in sat)
    return n_sat, n_plain

def main(args):
    files = []
    for a in args:
        if os.path.isdir(a):
            files += sorted(os.path.join(a, f) for f in os.listdir(a) if f.endswith('.spv'))
        else:
            files.append(a)
    bad = 0
    for f in files:
        s, p = check(f)
        if s and p:
            print(f'{f}: {s} saturating and {p} plain FP8 conversions in one kernel')
            bad += 1
    print(f'fp8_mix_check: {len(files)} modules, {bad} mixed')
    return 1 if bad else 0

if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
