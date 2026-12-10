"""Build one pipeline of the RDNA3 network the way build-mochizuki-runtime.cmd does, with defines changed.

    python -I one_spv.py <mochizuki dir> <pipeline> <out.spv> [NAME=VALUE | -NAME]...

NAME=VALUE replaces or adds a define, -NAME removes it. Same glslang, unrolling and --no-quad as the shipped
shaders-rdna3 set, so with no changes the output is byte for byte that set's g_<pipeline>.spv.
"""
import json
import sys
from pathlib import Path


def main():
    mz, name, out = Path(sys.argv[1]).resolve(), sys.argv[2], Path(sys.argv[3]).resolve()
    sys.path.insert(0, str(mz / 'windows/build'))
    import build_network as bn
    bn.QUAD = False
    bn.SHADERS = mz / 'linux/shaders'
    e = json.loads((mz / 'linux/shaders/rdna3/pipelines.json').read_text())['pipelines'][name]
    defines = list(e['defines'])
    for c in sys.argv[4:]:
        key = c.lstrip('-').split('=')[0]
        defines = [d for d in defines if d.split('=')[0] != key]
        if not c.startswith('-'):
            defines.append(c)
    out.parent.mkdir(parents=True, exist_ok=True)
    bn.glslang('rdna3', bn.SHADERS / 'rdna3' / e['source'], defines, out,
               unroll=e['source'] in bn.UNROLLED, network=True)


if __name__ == '__main__':
    main()
