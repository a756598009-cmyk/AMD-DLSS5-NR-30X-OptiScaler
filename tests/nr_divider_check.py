"""What tests\\nr_divider_smoke.cpp wrote with the divider on, against the same frames without NR and with it.

    nr_divider_check.py <without> <with> <divider> <w> <h> [--texel 4|8] [--split 0.5] [--swap] [--line N]
                        [--before-upscaler]

Each folder holds NNNN.raw frames; only the frames in all three are compared. Each side has to be byte for byte the
picture it stands for; --line leaves N columns out on each side of the cut (the overlay's line). --before-upscaler
(8-byte texels): the upscaler's history mixes the sides there, so it prints how far instead, in 8-bit levels.
"""
import argparse
import pathlib
import sys

import numpy as np

p = argparse.ArgumentParser()
p.add_argument("without", type=pathlib.Path)
p.add_argument("with_", type=pathlib.Path)
p.add_argument("divider", type=pathlib.Path)
p.add_argument("w", type=int)
p.add_argument("h", type=int)
p.add_argument("--texel", type=int, default=8)
p.add_argument("--split", type=float, default=0.5)
p.add_argument("--swap", action="store_true")
p.add_argument("--line", type=int, default=0)
p.add_argument("--before-upscaler", action="store_true")
a = p.parse_args()

cut = int(np.floor(a.split * a.w + 0.5))
left, right = (a.with_, a.without) if a.swap else (a.without, a.with_)
names = sorted(set.intersection(*({f.name for f in d.glob("*.raw")} for d in (a.without, a.with_, a.divider))))
frame = lambda d, n: np.fromfile(d / n, np.uint16 if a.texel == 8 else np.uint8).reshape(a.h, a.w, 4)


def levels(x):
    c = np.clip(np.nan_to_num(x.view(np.float16).astype(np.float32)[..., :3]), 0, None)
    return 255 * (c / (1 + c)) ** (1 / 2.2)


failed = not names
for n in names:
    l, r, d = frame(left, n), frame(right, n), frame(a.divider, n)
    if a.before_upscaler:
        want = np.where(np.arange(a.w)[None, :, None] < cut, levels(l), levels(r))
        column = np.abs(levels(d) - want).max(2).mean(0)
        reach = {t: [int(max([cut - x for x in np.nonzero(column > t)[0] if x < cut], default=0)),
                     int(max([x + 1 - cut for x in np.nonzero(column > t)[0] if x >= cut], default=0))] for t in (8, 4, 2, 1)}
        print(n, "columns left and right of the line that differ by more than N levels on average:", reach)
        continue
    wrong = [int((d[:, :max(cut - a.line, 0)] != l[:, :max(cut - a.line, 0)]).sum()),
             int((d[:, cut + a.line:] != r[:, cut + a.line:]).sum())]
    changed = int((l != r).sum())
    ok = wrong == [0, 0] and changed > 0
    failed |= not ok
    print("ok  " if ok else "FAIL", n, f"wrong values left {wrong[0]}, right {wrong[1]}; NR changes {changed}")
sys.exit(failed)
