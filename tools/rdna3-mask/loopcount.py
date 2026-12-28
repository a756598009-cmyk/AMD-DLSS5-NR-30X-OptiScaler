"""Count instructions in each matrix loop of gfx11 kernels (LLPC or driver disassembly), and in the whole kernel.

    python -I loopcount.py [--loops] <file.isa>...

A matrix loop is a backward branch whose body holds a v_wmma; nested loops are reported each. Per kernel/loop:
WMMA, VALU (vector ALU without WMMA), the share of VALU that only moves 16-bit halves (v_mov_b16, v_perm_b32,
v_cndmask_b16, *_b16/_f16 with .l/.h operands), half-wave exchanges, conversions, packed math, SALU, memory, LDS,
scratch. The cost model of the rdna3-fp8 measurements (WMMA f16 ~32 cycles, VALU ~1 issue each, the two adding up)
gives VALU% = VALU / (VALU + 32 * WMMA).
"""
import re
import sys
from collections import Counter


def lines_of(path):
    out = []
    for raw in open(path, encoding='utf-8', errors='replace'):
        t = raw.split(';', 1)[0].split('//', 1)[0].rstrip()
        if not t.strip():
            continue
        m = re.match(r'^\s*([.\w$]+):\s*$', t)
        if m:
            out.append(('label', m.group(1).lstrip('.').removeprefix('L') if m.group(1).startswith('.L') else m.group(1)))
            continue
        if not t[:1].isspace():
            continue
        out.append(('ins', t.strip()))
    return out


def norm(l):
    return l[2:] if l.startswith('.L') else l


def classify(ins):
    c = Counter()
    for t in ins:
        op = t.split()[0]
        if op.startswith(('s_waitcnt', 's_delay_alu', 's_nop', 's_clause', 's_waitcnt_depctr')):
            c['wait/hint'] += 1
            continue
        c['all'] += 1
        if op.startswith('v_wmma'):
            c['wmma'] += 1
        elif op.startswith('v_'):
            c['valu'] += 1
            parts = 2 if '::' in t else 1
            if parts == 2:
                c['vopd'] += 1
            if op.startswith(('v_mov_b16', 'v_perm_b32', 'v_cndmask_b16')) or re.search(r'v\d+\.[lh]\b', t) \
                    and op.startswith(('v_mov', 'v_cndmask', 'v_and_b16', 'v_or_b16', 'v_lshl')):
                c['half moves'] += 1
            if op.startswith('v_permlane'):
                c['permlane'] += 1
            if op.startswith('v_cvt'):
                c['cvt'] += 1
            if op.startswith('v_pk_'):
                c['packed'] += 1
            if op.startswith(('v_fma', 'v_mul', 'v_add', 'v_sub', 'v_dual_fma', 'v_dual_mul', 'v_dual_add')):
                c['arith'] += 1
        elif op.startswith('s_'):
            c['salu/branch'] += 1
        elif op.startswith(('ds_',)):
            c['lds'] += 1
        elif op.startswith('scratch_') or ('buffer_' in op and 'scratch' in t):
            c['scratch'] += 1
        elif op.startswith(('buffer_', 'global_', 'image_', 'flat_')):
            c['vmem'] += 1
    return c


def fmt(c):
    w, v = c['wmma'], c['valu']
    share = 100.0 * v / (v + 32 * w) if (v + w) else 0.0
    return (f"wmma {w:5d}  valu {v:6d} ({v / w if w else 0:5.1f}/wmma, {share:4.1f}% of time)  half-moves {c['half moves']:5d}"
            f"  permlane {c['permlane']:4d}  cvt {c['cvt']:5d}  pk {c['packed']:5d}  salu {c['salu/branch']:5d}"
            f"  vmem {c['vmem']:4d}  lds {c['lds']:4d}  scratch {c['scratch']:4d}")


def main():
    show_loops = '--loops' in sys.argv
    for f in [a for a in sys.argv[1:] if not a.startswith('--')]:
        L = lines_of(f)
        head = open(f, encoding='utf-8', errors='replace').readline().strip()
        stats = ' '.join(x for x in head.split() if x.startswith(('vgpr=', 'scratch=')))
        ins = [t for k, t in L if k == 'ins']
        name = f.replace('\\', '/').split('/')[-1].replace('.spv.isa', '')
        print(f'{name:28s} {stats:22s} {fmt(classify(ins))}')
        if not show_loops:
            continue
        pos, idx = {}, []
        for k, t in L:
            if k == 'label':
                pos[norm(t)] = len(idx)
            else:
                idx.append(t)
        last = {}
        for i, t in enumerate(idx):
            m = re.match(r'^s_c?branch\w*\s+(\S+)', t)
            if m and norm(m.group(1)) in pos and pos[norm(m.group(1))] <= i:
                last[norm(m.group(1))] = i   # the loop's last back edge
        for h, i in sorted(last.items(), key=lambda x: pos[x[0]]):
            body = idx[pos[h]:i + 1]
            c = classify(body)
            if c['wmma']:
                print(f'    loop {h:8s} {len(body):5d} lines  {fmt(c)}')


if __name__ == '__main__':
    main()
