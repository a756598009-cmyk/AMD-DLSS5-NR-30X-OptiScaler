"""gfx11: a v_wmma whose A or B operand is the D of the v_wmma right before it, with no instruction between them.

    python -I wmmahaz.py <file.isa>...

The RDNA3 ISA guide requires one independent instruction (or a v_nop) between a WMMA and a WMMA that reads its
result as A/B (as C it is forwarded). A compiler that misses it reads stale registers.
"""
import re
import sys


def rng(o):
    m = re.match(r'v\[(\d+):(\d+)\]', o)
    if m:
        return set(range(int(m.group(1)), int(m.group(2)) + 1))
    m = re.match(r'v(\d+)$', o)
    return {int(m.group(1))} if m else set()


def main():
    for f in sys.argv[1:]:
        prev, hits = None, []
        for n, raw in enumerate(open(f, encoding='utf-8', errors='replace'), 1):
            line = raw.split(';', 1)[0].split('//', 1)[0].strip()
            if not line or line.endswith(':'):
                continue
            op = line.split()[0]
            if op.startswith(('s_delay_alu', 's_waitcnt_depctr')):
                continue   # scheduling hints, not instructions that separate the two
            ops = [o.strip() for o in re.split(r',(?![^\[]*\])', line.split(None, 1)[1])] if ' ' in line else []
            if op.startswith('v_wmma'):
                if prev and (rng(ops[1]) | rng(ops[2])) & prev[1]:
                    hits.append((n, line, prev[0]))
                prev = (n, rng(ops[0]))
            else:
                prev = None
        print(f'{f.replace(chr(92), "/").split("/")[-1]}: {len(hits)} back-to-back A/B-on-D')
        for n, line, p in hits:
            print(f'    line {n} (after {p}): {line}')


if __name__ == '__main__':
    main()
