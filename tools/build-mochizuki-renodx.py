"""build-mochizuki-renodx.py <upstream> <out> <scratch> <glslang>: the RenoDX stage's Vulkan shaders (nr_renodx.cpp).

RenoDX's HLSL is built with Slang the way RenoDX builds its own Vulkan path (RENODX_VULKAN), as upstream's
windows/build/build_renodx.sh does (v0.1.0): the resolve again with NR_PREP_RESOLVE for [Preprocess]'s proxy, the
preprocess and debug kernels and Passes (fast) in GLSL. Slang 2026.19 is downloaded into
<upstream>/toolchain on first use. After TheAutomatic/dlss-5-amd-project's tools/build/mochizuki-renodx.py (GPL-3.0).
"""
import hashlib
import io
import sys
import subprocess
import urllib.request
import zipfile
from pathlib import Path

KERNELS = ('v6_linearize v6_autoscale v6_exposure_scale v6_encode v6_resolve '
           'v6_pedestal_reduce v6_pedestal_reduce_unshaped v6_commit v6_commit_exposure '
           'v6_resolve_commit v6_resolve_commit_up legacy_encode legacy_decode legacy_decode_up legacy_reduce legacy_reduce_unshaped '
           'legacy_apply legacy_decode_reduce look_compose look_upsample look_band').split()
PREP_RESOLVE = 'v6_resolve v6_resolve_commit v6_pedestal_reduce_unshaped'.split()
FOV = ('v6_encode v6_resolve_commit_up v6_pedestal_reduce_unshaped legacy_encode legacy_decode_up legacy_reduce_unshaped '
       'legacy_decode_reduce look_compose look_upsample').split()
FAST = 'halo_filter st_fb_in st_prep st_box st_apply il il0 il_mv il_pp'.split()
SLANG = 'https://github.com/shader-slang/slang/releases/download/v2026.19/slang-2026.19-windows-x86_64.zip'
SLANG_SHA = 'fc922f214b5d115f663932e59e80e0f6b6cc6fae140979cf307da6459b6f8f33'


def slangc(upstream):
    target = upstream / 'toolchain/slang-2026.19'
    compiler = target / 'bin/slangc.exe'
    if not compiler.is_file():
        data = urllib.request.urlopen(SLANG).read()
        if hashlib.sha256(data).hexdigest() != SLANG_SHA:
            raise SystemExit('slang checksum mismatch')
        zipfile.ZipFile(io.BytesIO(data)).extractall(target)
    return compiler


def main(upstream, out, scratch, glslang):
    upstream, out, scratch = Path(upstream), Path(out), Path(scratch)
    source = upstream / 'windows/shaders/renodx'
    prep = upstream / 'windows/shaders/renodx-prep'
    slang = slangc(upstream)
    out.mkdir(parents=True, exist_ok=True)
    scratch.mkdir(parents=True, exist_ok=True)
    for kernel in KERNELS:
        wrapper = scratch / ('vk_' + kernel + '.comp.slang')
        wrapper.write_text('#define RENODX_VULKAN 1\n#include "' + kernel + '.cs_5_1.hlsl"\n', encoding='utf8')
        shifts = ['-fvk-t-shift', '0', 'all', '-fvk-u-shift', '4', 'all'] if kernel.startswith('legacy_reduce') or kernel == 'legacy_apply' else []
        subprocess.run([str(slang), str(wrapper), '-I', str(source), '-target', 'spirv', '-profile', 'glsl_460',
                        '-entry', 'main', '-stage', 'compute', '-O2', *shifts, '-o', str(out / ('renodx_' + kernel + '.spv'))], check=True)
    for kernel in PREP_RESOLVE:
        wrapper = scratch / ('vk_' + kernel + '_prep.comp.slang')
        wrapper.write_text('#define RENODX_VULKAN 1\n#define NR_PREP_RESOLVE 1\n#include "' + kernel + '.cs_5_1.hlsl"\n',
                           encoding='utf8')
        subprocess.run([str(slang), str(wrapper), '-I', str(source), '-I', str(prep), '-target', 'spirv', '-profile',
                        'glsl_460', '-entry', 'main', '-stage', 'compute', '-O2',
                        '-o', str(out / ('renodx_' + kernel + '_prep.spv'))], check=True)
    # NRSpatialCompression (upstream 0.1.1): the programs between the frame and the packed grid, built with NR_FOVEATE
    for kernel in FOV + ['v6_pedestal_reduce_unshaped_prep']:
        base = kernel.removesuffix('_prep')
        wrapper = scratch / ('vk_' + kernel + '_fov.comp.slang')
        wrapper.write_text('#define RENODX_VULKAN 1\n' + ('#define NR_PREP_RESOLVE 1\n' if kernel != base else '') +
                           '#define NR_FOVEATE 1\n#include "' + base + '.cs_5_1.hlsl"\n', encoding='utf8')
        shifts = ['-fvk-t-shift', '0', 'all', '-fvk-u-shift', '4', 'all'] if kernel.startswith('legacy_reduce') else []
        subprocess.run([str(slang), str(wrapper), '-I', str(source), '-I', str(prep), '-target', 'spirv', '-profile',
                        'glsl_460', '-entry', 'main', '-stage', 'compute', '-O2', *shifts,
                        '-o', str(out / ('renodx_' + kernel + '_fov.spv'))], check=True)
    # renodx_prep_fused.spv: Preprocess with RenoDX's SDR encode and decode folded in (upstream 0.0.9)
    subprocess.run([str(glslang), '-V', '--target-env', 'vulkan1.3', '-DPREP_FUSED', '-I' + str(prep),
                    str(prep / 'renodx_prep.comp'), '-o', str(out / 'renodx_prep_fused.spv')], check=True)
    for kernel in ('renodx_prep', 'renodx_prep_encode', 'renodx_debug'):
        subprocess.run([str(glslang), '-V', '--target-env', 'vulkan1.3', '-I' + str(prep),
                        str(prep / (kernel + '.comp')), '-o', str(out / (kernel + '.spv'))], check=True)
    for kernel in ('renodx_prep_encode', 'renodx_debug'):
        subprocess.run([str(glslang), '-V', '--target-env', 'vulkan1.3', '-DNR_FOVEATE', '-I' + str(prep),
                        str(prep / (kernel + '.comp')), '-o', str(out / (kernel + '_fov.spv'))], check=True)
    subprocess.run([str(glslang), '-V', '--target-env', 'vulkan1.3', '-I' + str(prep),
                    str(prep / 'renodx_fov_guides.comp'), '-o', str(out / 'renodx_fov_guides.spv')], check=True)
    fast = upstream / 'windows/shaders/renodx-fast'
    # a dynamic resolution: last frame's Interleaved / fast-pass state carried into a new size, three formats
    for suffix, define in (('16f', []), ('32f', ['-DCARRY_32F']), ('r32f', ['-DCARRY_R32F'])):
        subprocess.run([str(glslang), '-V', '--target-env', 'vulkan1.3', *define, str(fast / 'il_carry.comp'),
                        '-o', str(out / ('renodx_il_carry' + suffix + '.spv'))], check=True)
    for kernel in FAST:
        subprocess.run([str(glslang), '-V', '--target-env', 'vulkan1.3', '-I' + str(fast),
                        str(fast / (kernel + '.comp')), '-o', str(out / ('renodx_' + kernel + '.spv'))], check=True)
    # Interleaved with the Style grade in closed form (upstream 0.1.0's [Network] Style Grade Acceleration)
    for kernel in ('il', 'il0'):
        subprocess.run([str(glslang), '-V', '--target-env', 'vulkan1.3', '-DNR_STYLE_GRADE_CLOSED', '-I' + str(fast),
                        str(fast / (kernel + '.comp')), '-o', str(out / ('renodx_' + kernel + '_ga.spv'))], check=True)
    (out / 'RenoDX-LICENSE.txt').write_bytes((source / 'LICENSE').read_bytes())


if __name__ == '__main__':
    main(*sys.argv[1:5])
