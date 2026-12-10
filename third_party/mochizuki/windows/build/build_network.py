#!/usr/bin/env python3
"""Build the Windows network (AMD proprietary driver, LLPC) from windows/shaders/<arch>/pipelines.json.

    build_network.py <arch> [--out DIR] [--check DIR]

Writes (default build/windows/<arch>/network):
    g_<name>.spv + the four marker files   the network, what --spv-dir points at
    runtime/                                 the passes around it (windows/shaders/passes)
    g_<name>_grade.spv                      style_grade: the post block with the Natural/Cinematic grade
    g_<name>_grade_accel.spv                the same grade in closed form (rdna4)
    temporal/                                the temporal variants (+ their _grade twins) and the motion estimator

LLPC leaves the large per-fragment loops of fswin_t.comp rolled and spills the arrays they
index to scratch, so every fswin_t pipeline is preprocessed (ffwd3_t, attn and vit_attn too: UNROLLED below),
its pair quantisation loops made
four-wide (windows/build/quad_quant_glsl.py; --no-quad keeps them; it also drops the f32 -> f16 -> f32
round trips RADV deletes anyway, NR_Q32_DIRECT=0 in the environment keeps them), fully unrolled
(windows/build/unroll_glsl.py) and compiled from the result.

--tree linux builds linux/shaders/<arch> (the RDNA3 network, from mauri870/DLSSNR-RDNA3) the same way, for LLPC.

The host must be compiled with the same constants: windows/build/arch/<arch>.sh.
--check DIR compares every network SPV and marker with DIR byte for byte and
lists the differences (exit 1 if any).
"""
import argparse
import json
import shutil
import subprocess
import sys
from pathlib import Path

R = Path(__file__).resolve().parents[2]
RUNTIME = ['runtime_alpha', 'runtime_encode', 'runtime_transfer', 'runtime_upscale', 'runtime_prep', 'runtime_depth', 'cascade_lograt', 'cascade_blur', 'cascade_feed', 'runtime_dehalo', 'runtime_predict_gain', 'runtime_predict_apply',
           'runtime_downscale', 'runtime_taps', 'runtime_blit']
# runtime passes built from another pass's source with defines: name -> (source, defines)
RUNTIME_VARIANTS = {'runtime_transfer_store': ('runtime_transfer', ['NR_STORE_NATIVE'])}
MOTION = ['motion_luma', 'motion_estimate']


QUAD = True   # --no-quad: the pair loops as written (A/B)
SHADERS = R / 'windows/shaders'   # --tree linux: linux/shaders, for the RDNA3 network
# The sources whose pipelines are unrolled (unroll_glsl.py) before glslang: fswin_t (LLPC spills the arrays its rolled
# loops index), and ffwd3_t, attn and vit_attn, so that no loop indexes an array of cooperative matrices with its
# loop variable.
UNROLLED = {'fswin_t.comp', 'ffwd3_t.comp', 'attn.comp', 'vit_attn.comp'}


def glslang(arch, src, defines, out, unroll=False, network=False):
    if unroll or (network and QUAD):
        pre = out.with_suffix('.pre.comp')
        r = subprocess.run([str(R / 'toolchain/glslang/bin/glslang'), '-E', '-I' + str(SHADERS / arch / 'include'),
                            '-I' + str(R / 'windows/shaders/passes/include')] + ['-D' + d for d in defines] + [str(src)],
                           capture_output=True, text=True)
        if r.returncode:
            sys.exit(f'glslang -E failed on {src}:\n{r.stdout}{r.stderr}')
        pre.write_text(r.stdout)
        if QUAD:
            subprocess.run([sys.executable, str(R / 'windows/build/quad_quant_glsl.py'), str(pre), str(pre)],
                           check=True, stdout=subprocess.DEVNULL)
        if unroll:
            subprocess.run([sys.executable, str(R / 'windows/build/unroll_glsl.py'), str(pre), str(pre)],
                           check=True, stdout=subprocess.DEVNULL)
        src, defines = pre, []
    cmd = [str(R / 'toolchain/glslang/bin/glslang'), '-V', '--target-env', 'vulkan1.3',
           '-I' + str(SHADERS / arch / 'include'), '-I' + str(R / 'windows/shaders/passes/include')]
    cmd += ['-D' + d for d in defines] + [str(src), '-o', str(out)]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        sys.exit(f'glslang failed on {src}:\n{r.stdout}{r.stderr}')
    if unroll or (network and QUAD):
        src.unlink()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('arch')
    ap.add_argument('--out', type=Path)
    ap.add_argument('--define', action='append', default=[],
                    help='extra define for every network pipeline (diagnostics, e.g. NR_PROF_OFF=...)')
    ap.add_argument('--check', type=Path)
    ap.add_argument('--no-quad', action='store_true',
                    help='keep the pair quantisation loops (windows/build/quad_quant_glsl.py off)')
    ap.add_argument('--tree', choices=['windows', 'linux'], default='windows',
                    help='linux: the network of linux/shaders/<arch> (RDNA3), preprocessed the same way')
    ap.add_argument('--int8', action='store_true',
                    help='the INT8 network of pipelines.json "int8" (RDNA2): its defines per pipeline, its marker')
    a = ap.parse_args()
    global QUAD, SHADERS
    QUAD = not a.no_quad
    SHADERS = R / a.tree / 'shaders'
    table = json.loads((SHADERS / a.arch / 'pipelines.json').read_text())
    out = a.out or R / 'build/windows' / a.arch / 'network'
    if out.exists():
        shutil.rmtree(out)
    out.mkdir(parents=True)

    pipelines = table['pipelines']
    if a.int8:
        i8 = table['int8']
        for name, extra in i8['add'].items():
            pipelines[name]['defines'] = pipelines[name]['defines'] + extra
        table['markers']['shader-constants.txt'].append(f"int8 {i8['marker']}")
    # post_no_out1 in the manifest tells the host that the post kernels never write their second output (it makes
    # that image 1x1): it has to say what they are built with.
    consts = dict(r.split() for r in table['markers']['shader-constants.txt'][1:])
    if consts.get('post_no_out1') == '1' and 'NR_POST_NO_OUT1=1' not in pipelines['fswinimagepost32']['defines']:
        sys.exit('pipelines.json: post_no_out1 1, but fswinimagepost32 is built without NR_POST_NO_OUT1=1')
    for name, e in pipelines.items():
        glslang(a.arch, SHADERS / a.arch / e['source'], e['defines'] + a.define, out / f'g_{name}.spv',
                unroll=e['source'] in UNROLLED, network=True)
    for name, text in table['markers'].items():
        (out / name).write_text('\n'.join(text) + '\n' if isinstance(text, list) else text + '\n')
    (out / 'runtime').mkdir()
    (out / 'temporal').mkdir()
    for name, v in table['variants'].items():
        base = pipelines[v['base']]
        glslang(a.arch, SHADERS / a.arch / base['source'], base['defines'] + v['add'] + a.define,
                out / 'temporal' / f'{name}.spv', unroll=base['source'] in UNROLLED, network=True)
    grade = table['style_grade']
    # _grade: the table form; _grade_accel (where the table has accel_add): the same grade in closed form
    for suffix, add in (('_grade', grade['add']), ('_grade_accel', grade.get('accel_add'))):
        if add is None:
            continue
        for name in grade['pipelines']:
            e = pipelines[name]
            glslang(a.arch, SHADERS / a.arch / e['source'], e['defines'] + a.define + add,
                    out / f'g_{name}{suffix}.spv', unroll=e['source'] in UNROLLED, network=True)
        for name in grade['variants']:
            base = pipelines[table['variants'][name]['base']]
            glslang(a.arch, SHADERS / a.arch / base['source'],
                    base['defines'] + table['variants'][name]['add'] + a.define + add, out / 'temporal' / f'{name}{suffix}.spv',
                    unroll=base['source'] in UNROLLED, network=True)
    for k in MOTION:
        glslang(a.arch, R / 'windows/shaders/passes' / f'{k}.comp', [], out / 'temporal' / f'{k}.spv')
    shutil.copy2(out / 'shader-constants.txt', out / 'temporal' / 'shader-constants.txt')
    for k in RUNTIME:
        glslang(a.arch, R / 'windows/shaders/passes' / f'{k}.comp', [], out / 'runtime' / f'{k}.spv')
    for k, (src, defines) in RUNTIME_VARIANTS.items():
        glslang(a.arch, R / 'windows/shaders/passes' / f'{src}.comp', defines, out / 'runtime' / f'{k}.spv')
    # runtime_upscale.spv carries AMD FidelityFX Super Resolution 1 (MIT): its notice goes with it
    shutil.copy2(R / 'windows/shaders/passes/include/fsr1/LICENSE.txt', out / 'runtime' / 'FidelityFX-FSR1-LICENSE.txt')
    print(f'{out}: {len(pipelines) + len(grade["pipelines"])} network pipelines, '
          f'{len(table["variants"]) + len(grade["variants"]) + len(MOTION)} temporal, '
          f'{len(RUNTIME) + len(RUNTIME_VARIANTS)} runtime')

    if a.check:
        bad = [p.name for p in sorted(out.iterdir()) if p.is_file()
               if not (a.check / p.name).is_file() or (a.check / p.name).read_bytes() != p.read_bytes()]
        print('check against', a.check, ':', 'identical' if not bad else 'DIFFERENT: ' + ' '.join(bad))
        sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
