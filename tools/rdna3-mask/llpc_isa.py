"""Offline gfx11 machine code for compute SPIR-V, wave32, through LLPC (amdllpc from RGA).

    python -I llpc_isa.py --amdllpc <amdllpc.exe> [--gfxip 11.0.0] --out DIR <file.spv>...

The Windows AMD Vulkan driver compiles with LLPC too, but its LLVM is not this one, so treat the result as close,
not as the driver's. The runtime requires 32-lane subgroups; amdllpc has no switch for that, so each SPIR-V is first
compiled once to dump the pipeline it auto-lays-out, then that pipeline is recompiled with waveSize = 32.
Writes DIR/<spv>.isa: a statistics line, then the disassembly.
"""
import argparse
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


def stat(log, key):
    m = re.search(r'\.' + key + r':\s*0x([0-9a-fA-F]+)', log)
    return int(m.group(1), 16) if m else -1


def compile_one(amdllpc, gfxip, spv, out):
    with tempfile.TemporaryDirectory() as t:
        t = Path(t)
        r = subprocess.run([amdllpc, f'-gfxip={gfxip}', '--enable-pipeline-dump', f'--pipeline-dump-dir={t}',
                            '-o', str(t / 'a.elf'), str(spv)], capture_output=True, text=True, errors='replace')
        pipes = list(t.glob('*.pipe'))
        if r.returncode or not pipes:
            return f'FAILED first pass ({r.returncode})'
        p = pipes[0]
        s = p.read_text()
        s = re.sub(r'^options\.waveSize = \d+', 'options.waveSize = 32', s, flags=re.M)
        s = re.sub(r'^options\.subgroupSize = \d+', 'options.subgroupSize = 32', s, flags=re.M)
        p.write_text(s)
        r = subprocess.run([amdllpc, f'-gfxip={gfxip}', '-v', '-o', str(t / 'b.elf'), str(p)],
                           capture_output=True, text=True, errors='replace', cwd=t)
        log = r.stdout + r.stderr
        if r.returncode or '.AMDGPU.disasm' not in log:
            return f'FAILED wave32 pass ({r.returncode})'
    dis = log.split('.AMDGPU.disasm', 1)[1].split('\n', 1)[1]
    end = dis.find('\n.text (size')
    dis = dis[:end if end > 0 else len(dis)]
    if stat(log, 'wavefront_size') != 32:
        return 'FAILED: not wave32'
    head = (f'vgpr={stat(log, "vgpr_count")} sgpr={stat(log, "sgpr_count")} lds={stat(log, "lds_size")} '
            f'scratch={stat(log, "scratch_memory_size")} wave=32 gfxip={gfxip}')
    (out / (spv.name + '.isa')).write_text(f'; {spv.name} {head}\n{dis}')
    return head


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--amdllpc', required=True)
    ap.add_argument('--gfxip', default='11.0.0')
    ap.add_argument('--out', required=True)
    ap.add_argument('spv', nargs='+')
    a = ap.parse_args()
    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=True)
    bad = 0
    for f in a.spv:
        res = compile_one(str(Path(a.amdllpc).resolve()), a.gfxip, Path(f).resolve(), out)
        bad += res.startswith('FAILED')
        print(f'{Path(f).name}: {res}', flush=True)
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
