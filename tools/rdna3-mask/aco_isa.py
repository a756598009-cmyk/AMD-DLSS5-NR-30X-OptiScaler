"""Disassemble an ACO record (NRPAL0) for gfx11 into the label form maskscan.py and loopcount.py read.

    python -I aco_isa.py <llvm-mc.exe> <mcpu> <record.nrp> <out.isa> [title]

llvm-mc prints branches as dword offsets; this sums the encodings to give every instruction its address and turns
each branch into `s_branch L<addr>` with an `L<addr>:` label at the target.
"""
import re
import struct
import subprocess
import sys


def main():
    mc, cpu, rec, out = sys.argv[1:5]
    title = sys.argv[5] if len(sys.argv) > 5 else rec
    b = open(rec, 'rb').read()
    if b[:6] == b'NRPAL0':
        n = struct.unpack_from('<I', b, 68)[0]
        ex = struct.unpack_from('<I', b, 36)[0]
        code = b[96 + 8 * n:96 + 8 * n + ex]
    else:
        code = b
    r = subprocess.run([mc, '-arch=amdgcn', f'-mcpu={cpu}', '--disassemble', '-show-encoding'],
                       input=' '.join('0x%02x' % x for x in code).encode(), capture_output=True)
    ins, addr = [], 0
    for line in r.stdout.decode(errors='replace').splitlines():
        m = re.match(r'^\s+(\S.*?)\s*;\s*encoding:\s*\[(.*)\]', line)
        if not m:
            continue
        size = len(m.group(2).split(','))
        ins.append((addr, m.group(1)))
        addr += size
    targets, text = set(), []
    for a, t in ins:
        m = re.match(r'^(s_c?branch\w*)\s+(-?\d+)$', t)
        if m:
            tgt = a + 4 + 4 * int(m.group(2))
            targets.add(tgt)
            t = f'{m.group(1)} L{tgt:x}'
        text.append((a, t))
    with open(out, 'w') as f:
        f.write(f'; {title} aco {cpu}\n')
        for a, t in text:
            if a in targets:
                f.write(f'L{a:x}:\n')
            f.write(f'\t{t}\n')
    print(f'{title}: {len(text)} instructions')


if __name__ == '__main__':
    main()
