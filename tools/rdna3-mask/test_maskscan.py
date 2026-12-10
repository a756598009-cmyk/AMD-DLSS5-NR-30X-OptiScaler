"""Hand-made functions for maskscan.py: each rule, and a look-alike of it that must not be flagged.

    python -I test_maskscan.py
"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import maskscan  # noqa: E402

W = 'v_wmma_f32_16x16x16_f16 v[0:7], v[8:15], v[16:23], v[0:7]'


def fn(body):
    return '_amdgpu_cs_main:\n' + '\n'.join('\t' + l if not l.endswith(':') else l for l in body.strip().splitlines()) \
        + '\n\ts_endpgm\n'


CASES = [
    # name, expected flagged sites, body
    ('top level', 0, W),
    ('and_saveexec', 1, f'''
v_cmp_gt_u32_e32 vcc_lo, s4, v1
s_and_saveexec_b32 s0, vcc_lo
s_cbranch_execz .LBB0_2
{W}
BB0_2:
s_or_b32 exec_lo, exec_lo, s0
'''),
    ('and_saveexec, restored before', 0, f'''
v_cmp_gt_u32_e32 vcc_lo, s4, v1
s_and_saveexec_b32 s0, vcc_lo
s_cbranch_execz .LBB0_2
v_mov_b32_e32 v1, 0
BB0_2:
s_or_b32 exec_lo, exec_lo, s0
{W}
'''),
    ('v_cmpx', 1, f'''
s_mov_b32 s2, exec_lo
v_cmpx_gt_u32_e64 s4, v4
{W}
s_or_b32 exec_lo, exec_lo, s2
'''),
    ('v_cmp (not cmpx)', 0, f'''
v_cmp_gt_u32_e64 s5, s4, v4
{W}
'''),
    ('restore by s_mov exec from saved copy', 0, f'''
s_mov_b32 s3, exec_lo
v_cmpx_gt_u32_e64 s4, v4
v_mov_b32_e32 v1, 0
s_mov_b32 exec_lo, s3
{W}
'''),
    ('saved copy overwritten before the restore', 1, f'''
s_mov_b32 s3, exec_lo
v_cmpx_gt_u32_e64 s4, v4
s_add_i32 s3, s3, 1
s_mov_b32 exec_lo, s3
{W}
'''),
    ('mask saved while already partial does not restore full', 1, f'''
v_cmpx_gt_u32_e64 s4, v4
s_mov_b32 s3, exec_lo
v_cmpx_gt_u32_e64 s5, v4
s_mov_b32 exec_lo, s3
{W}
'''),
    ('s_mov exec -1', 0, f'''
v_cmpx_gt_u32_e64 s4, v4
s_mov_b32 exec_lo, -1
{W}
'''),
    ('s_xor exec', 1, f'''
s_xor_b32 exec_lo, exec_lo, s6
{W}
'''),
    ('join of a partial and a full path', 1, f'''
s_cmp_eq_u32 s1, 0
s_cbranch_scc1 .LBB0_3
v_cmpx_gt_u32_e64 s4, v4
BB0_3:
{W}
'''),
    ('join of two full paths (scalar branch)', 0, f'''
s_cmp_eq_u32 s1, 0
s_cbranch_scc1 .LBB0_3
v_mov_b32_e32 v1, 0
s_branch .LBB0_4
BB0_3:
v_mov_b32_e32 v1, 1
BB0_4:
{W}
'''),
    ('divergent loop body', 1, f'''
s_mov_b32 s2, 0
BB0_1:
{W.replace('v[0:7], v[8', 'v[40:47], v[8')}
v_cmp_le_u32_e32 vcc_lo, s4, v2
s_or_b32 s2, vcc_lo, s2
s_and_not1_b32 exec_lo, exec_lo, s2
s_cbranch_execnz .LBB0_1
s_or_b32 exec_lo, exec_lo, s2
{W}
v_permlanex16_b32 v1, v1, s0, s1 op_sel:[1,0]
'''),
    ('after the divergent loop, accumulator clobbered', 1, f'''
s_mov_b32 s2, 0
BB0_1:
v_cmp_le_u32_e32 vcc_lo, s4, v2
s_or_b32 s2, vcc_lo, s2
s_and_not1_b32 exec_lo, exec_lo, s2
s_cbranch_execnz .LBB0_1
s_mov_b32 s2, s7
s_or_b32 exec_lo, exec_lo, s2
{W}
'''),
    ('if/else: else arm flagged, after the join not', 1, f'''
v_cmp_gt_u32_e32 vcc_lo, s4, v1
s_and_saveexec_b32 s0, vcc_lo
s_xor_b32 s0, exec_lo, s0
s_cbranch_execz .LBB0_2
v_mov_b32_e32 v3, 1
BB0_2:
s_or_saveexec_b32 s0, s0
{W}
s_xor_b32 exec_lo, exec_lo, s0
s_cbranch_execz .LBB0_4
{W.replace('v[0:7], v[8', 'v[40:47], v[8')}
BB0_4:
s_or_b32 exec_lo, exec_lo, s0
{W}
'''),
    ('if/else with s_and_not1_saveexec: else arm flagged, after the join not', 1, f'''
v_cmp_ne_u32_e32 vcc_lo, 0, v254
s_and_saveexec_b32 s1, vcc_lo
s_xor_b32 s1, exec_lo, s1
s_cbranch_execz .LBB0_4
v_mov_b32_e32 v24, 1
BB0_4:
s_and_not1_saveexec_b32 s1, s1
s_cbranch_execz .LBB0_6
{W.replace('v[0:7], v[8', 'v[40:47], v[8')}
BB0_6:
s_or_b32 exec_lo, exec_lo, s1
{W}
'''),
    ('s_and_not1_saveexec from an unknown mask does not restore', 1, f'''
s_and_not1_saveexec_b32 s1, s6
s_or_b32 exec_lo, exec_lo, s1
{W}
'''),
    ('whole-wave mode inside a branch (s_or_saveexec -1)', 1, '''
s_mov_b32 s2, exec_lo
v_cmpx_gt_u32_e64 s4, v4
s_or_saveexec_b32 s3, -1
v_permlanex16_b32 v2, v1, 0, 0
s_mov_b32 exec_lo, s3
v_permlanex16_b32 v7, v7, s2, 0xfedcba98
s_or_b32 exec_lo, exec_lo, s2
'''),
    ('permlanex16 under mask, FI clear', 1, '''
s_mov_b32 s2, exec_lo
v_cmpx_gt_u32_e64 s4, v4
v_permlanex16_b32 v7, v7, s2, 0xfedcba98
s_or_b32 exec_lo, exec_lo, s2
'''),
    ('driver label style (_L), wave64 exec', 1, f'''
s_mov_b64 s[0:1], exec
v_cmpx_gt_u32_e64 s4, v4
s_cbranch_execz _L12
{W}
_L12:
s_or_b64 exec, exec, s[0:1]
{W}
'''),
    ('back edge carries the mask to the loop head', 1, f'''
s_mov_b32 s9, 4
BB0_1:
{W}
v_cmpx_gt_u32_e64 s4, v4
s_add_i32 s9, s9, -1
s_cmp_lg_u32 s9, 0
s_cbranch_scc1 .LBB0_1
'''),
    ('loop restores before its back edge', 0, f'''
s_mov_b32 s9, 4
BB0_1:
{W}
s_mov_b32 s3, exec_lo
v_cmpx_gt_u32_e64 s4, v4
v_mov_b32_e32 v1, 0
s_or_b32 exec_lo, exec_lo, s3
s_add_i32 s9, s9, -1
s_cmp_lg_u32 s9, 0
s_cbranch_scc1 .LBB0_1
'''),
    ('64-bit saved pair partly overwritten', 1, f'''
s_mov_b64 s[0:1], exec
v_cmpx_gt_u32_e64 s4, v4
s_mov_b32 s1, 0
s_or_b64 exec, exec, s[0:1]
{W}
'''),
]


# B, C and the address written up front; A (v[64:71]) is what each case is about.
DEFS = '''
buffer_load_b128 v[16:19], v1, s[8:11], 0 offen
buffer_load_b128 v[20:23], v1, s[8:11], 0 offen offset:16
v_dual_mov_b32 v0, 0 :: v_dual_mov_b32 v3, 0
v_mov_b32_e32 v4, 0
v_mov_b32_e32 v5, 0
v_mov_b32_e32 v6, 0
v_mov_b32_e32 v7, 0
v_mov_b32_e32 v2, 0
v_mov_b32_e32 v1, 0
'''
WA = 'v_wmma_f32_16x16x16_f16 v[0:7], v[64:71], v[16:23], v[0:7]'
UNDEF = [
    ('A loaded on one path only (the dropped zero)', 1, f'''
s_cmp_ge_u32 s17, s4
s_cbranch_scc1 .LBB0_13
buffer_load_b128 v[64:67], v1, s[8:11], 0 offen
buffer_load_b128 v[68:71], v1, s[8:11], 0 offen offset:16
BB0_13:
{WA}
'''),
    ('A loaded, else zeroed', 0, f'''
s_cmp_ge_u32 s17, s4
s_cbranch_scc1 .LBB0_12
buffer_load_b128 v[64:67], v1, s[8:11], 0 offen
buffer_load_b128 v[68:71], v1, s[8:11], 0 offen offset:16
s_branch .LBB0_13
BB0_12:
v_dual_mov_b32 v64, 0 :: v_dual_mov_b32 v65, 0
v_dual_mov_b32 v66, 0 :: v_dual_mov_b32 v67, 0
v_dual_mov_b32 v68, 0 :: v_dual_mov_b32 v69, 0
v_dual_mov_b32 v70, 0 :: v_dual_mov_b32 v71, 0
BB0_13:
{WA}
'''),
    ('A loaded unconditionally', 0, f'''
buffer_load_b128 v[64:67], v1, s[8:11], 0 offen
buffer_load_b128 v[68:71], v1, s[8:11], 0 offen offset:16
{WA}
'''),
    ('A half loaded (one dword-quad missing)', 1, f'''
buffer_load_b128 v[64:67], v1, s[8:11], 0 offen
{WA}
'''),
    ('a store does not define its data register', 1, f'''
buffer_store_b128 v[64:67], v1, s[8:11], 0 offen
buffer_load_b128 v[68:71], v1, s[8:11], 0 offen offset:16
{WA}
'''),
]


def main():
    bad = 0
    for name, want, body in CASES:
        found, _ = maskscan.scan(fn(body))
        ok = len(found) == want and all('v[40:47]' in f[2] for f in found if 'v[40:47]' in body)
        bad += not ok
        print(f'{"ok  " if ok else "FAIL"} {name}: {len(found)} flagged, expected {want}')
    for name, want, body in UNDEF:
        found = maskscan.undefined_reads(fn(DEFS + body))
        ok = len(found) == want
        bad += not ok
        print(f'{"ok  " if ok else "FAIL"} unwritten operand, {name}: {len(found)} flagged, expected {want}')
    print('ALL OK' if not bad else f'{bad} FAILED')
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
