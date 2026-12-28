"""List every matrix instruction and half-wave exchange that may run with a partial EXEC mask (gfx11, wave32/64).

    python -I maskscan.py [--detail] <file.isa>...

On gfx11 a v_wmma reads the operand registers of every lane whatever EXEC is, so a matrix chain that the compiler sinks
under a per-lane branch multiplies whatever the switched-off lanes hold, and the code that fills those registers was
sunk with it. v_permlanex16 reads the partner lane even when it is off only with its fetch-inactive bit (op_sel[0]).

Input: AMD gfx11 disassembly as LLPC writes it (amdllpc -v, `BB0_2:` labels and `.LBB0_2` targets) or as the driver
returns it through VK_AMD_shader_info (`_L44:` labels). One function per file.

A forward data-flow over the control-flow graph tracks whether EXEC may be partial:
- partial after s_and_saveexec, s_or_saveexec (unless it ORs back a saved full mask), v_cmpx, and any other write to
  EXEC (s_and/s_and_not1/s_andn2/s_xor/s_mov from an unknown value);
- full again after `s_or exec, exec, sX` or `s_mov exec, sX` when sX holds a mask saved from a full EXEC (s_mov sX,
  exec / the saveexec destination), the complement of one (s_xor sX, exec, sX after a saveexec), or a divergent loop's
  exit accumulator (s_mov sX, 0 before the loop, s_or sX, ..., sX inside it); `s_mov exec, -1` too;
- a write to a tracked register by anything else forgets it; paths merge as "partial if any path is partial".
"""
import re
import sys
from collections import defaultdict

FLAG = ('v_wmma', 'v_swmmac', 'v_permlanex16', 'v_permlane16', 'v_permlane64')
BRANCH = re.compile(r'^s_(c?branch\w*)$')


def norm_label(t):
    t = t.strip()
    if t.startswith('.L'):
        t = t[2:]
    return t


def parse(text):
    """-> list of (lineno, opcode, operands list, raw) and label -> instruction index."""
    ins, labels = [], {}
    for n, raw in enumerate(text.splitlines(), 1):
        line = raw.split(';', 1)[0].split('//', 1)[0].rstrip()
        if not line.strip():
            continue
        m = re.match(r'^\s*([.\w$]+):\s*$', line)
        if m:
            labels[norm_label(m.group(1))] = len(ins)
            continue
        if not line[:1].isspace() and not re.match(r'^[sv]_', line):
            continue
        parts = line.strip().split(None, 1)
        op = parts[0]
        if not re.match(r'^[sv]_|^(buffer|global|ds|flat|scratch|image|exp)_', op):
            continue
        rest = parts[1] if len(parts) > 1 else ''
        ops = [o.strip() for o in re.split(r',(?![^\[]*\])', rest)] if rest else []
        ins.append((n, op, ops, raw.strip()))
    return ins, labels


def regs(o):
    """The SGPR numbers an operand names (s5, s[0:1]); vcc/exec as names."""
    o = o.split()[0] if o else o
    m = re.match(r'^s\[(\d+):(\d+)\]$', o)
    if m:
        return {f's{i}' for i in range(int(m.group(1)), int(m.group(2)) + 1)}
    m = re.match(r'^s(\d+)$', o)
    if m:
        return {o}
    if o in ('vcc', 'vcc_lo', 'vcc_hi'):
        return {'vcc'}
    return set()


def is_exec(o):
    return o.split()[0] in ('exec', 'exec_lo') if o else False


def blocks_of(ins, labels):
    starts = {0} | set(labels.values())
    for i, (_, op, ops, _) in enumerate(ins):
        if BRANCH.match(op) or op in ('s_endpgm', 's_setpc_b64'):
            starts.add(i + 1)
    starts = sorted(s for s in starts if s < len(ins))
    ranges = [(s, (starts[k + 1] if k + 1 < len(starts) else len(ins))) for k, s in enumerate(starts)]
    idx = {s: k for k, (s, _) in enumerate(ranges)}
    succ = defaultdict(list)
    for k, (s, e) in enumerate(ranges):
        _, op, ops, _ = ins[e - 1]
        if op in ('s_endpgm', 's_setpc_b64'):
            continue
        m = BRANCH.match(op)
        if m:
            tgt = norm_label(ops[0]) if ops else ''
            if tgt in labels and labels[tgt] in idx:
                succ[k].append(idx[labels[tgt]])
            if op != 's_branch' and e in idx:
                succ[k].append(idx[e])
        elif e in idx:
            succ[k].append(idx[e])
    return ranges, succ


# State: (partial, origin line, tracked) with tracked = frozenset of (reg-key, kind, partial)
def transfer(ins, s, e, state, report=None):
    partial, origin, tracked = state
    tr = {k: (kind, p) for k, kind, p in tracked}

    def key_of(o):
        r = regs(o)
        return ','.join(sorted(r)) if r else None

    def forget(written):
        for k in list(tr):
            if set(k.split(',')) & written:
                del tr[k]

    for i in range(s, e):
        n, op, ops, raw = ins[i]
        if report is not None and op.startswith(FLAG) and partial:
            report.append((n, op, raw, origin))
        dst = ops[0] if ops else ''
        srcs = ops[1:]
        if 'saveexec' in op:
            k = key_of(dst)
            before = partial
            src = tr.get(key_of(srcs[0])) if srcs else None
            if op.startswith('s_or_saveexec'):
                # -1: whole-wave mode around a reduction, every lane on
                partial = not ((srcs and srcs[0].strip() == '-1') or
                               (src and not src[1] and src[0] in ('saved', 'complement', 'acc')))
                if not partial:
                    origin = None
                kind = 'complement'
            elif op.startswith(('s_and_not1_saveexec', 's_andn2_saveexec')):
                # the else arm: EXEC = the other lanes, the destination the arm just left; together the saved mask
                partial, origin, kind = True, n, 'complement'
            else:
                if not (srcs and srcs[0].strip() == '-1'):
                    partial, origin = True, n
                kind = 'saved'
            forget(regs(dst))
            if k:
                tr[k] = (kind, before if kind == 'saved' else (src[1] if src and src[0] != 'acc' else True))
            continue
        if op.startswith('v_cmpx'):
            partial, origin = True, n
            continue
        if is_exec(dst) and op.startswith('s_'):
            others = [o for o in srcs if not is_exec(o)]
            ksrc = tr.get(key_of(others[0])) if others else None
            if op.startswith('s_or_b') and len(others) == 1 and len(srcs) == 2:
                if ksrc and not ksrc[1]:
                    partial, origin = False, None
                # exec | unknown keeps a full exec full and a partial one partial
            elif op.startswith('s_mov_b'):
                if srcs and srcs[0].strip() == '-1':
                    partial, origin = False, None
                elif ksrc and ksrc[0] == 'saved':
                    partial, origin = ksrc[1], (n if ksrc[1] else None)
                else:
                    partial, origin = True, n
            elif op.startswith(('s_and_b', 's_and_not1_b', 's_andn2_b', 's_xor_b', 's_and_not0', 's_andn1',
                                's_or_not1', 's_orn2', 's_nand', 's_nor', 's_xnor', 's_cselect', 's_wqm')):
                if not (op.startswith('s_and_b') and any(o.strip() == '-1' for o in srcs)):
                    partial, origin = True, n
            else:
                partial, origin = True, n
            continue
        if not op.startswith('s_') or not dst:
            continue
        written = regs(dst)
        if not written:
            continue
        k = key_of(dst)
        if op.startswith('s_mov_b') and srcs and is_exec(srcs[0]):
            forget(written)
            tr[k] = ('saved', partial)
        elif op.startswith('s_mov_b') and srcs and srcs[0].strip() == '0':
            forget(written)
            tr[k] = ('acc', partial)
        elif op.startswith('s_xor_b') and k in tr and tr[k][0] == 'saved' and any(is_exec(o) for o in srcs) \
                and any(key_of(o) == k for o in srcs):
            tr[k] = ('complement', tr[k][1])
        elif op.startswith('s_or_b') and k in tr and tr[k][0] == 'acc' and any(key_of(o) == k for o in srcs):
            pass   # the loop accumulator gathering the lanes that left
        else:
            forget(written)
    return partial, origin, frozenset((k, kind, p) for k, (kind, p) in tr.items())


def merge(a, b):
    if a is None:
        return b
    ta = {k: (kind, p) for k, kind, p in a[2]}
    tb = {k: (kind, p) for k, kind, p in b[2]}
    t = frozenset((k, ta[k][0], ta[k][1] or tb[k][1]) for k in ta if k in tb and ta[k][0] == tb[k][0])
    return (a[0] or b[0], a[1] if a[0] else b[1], t)


def scan(text):
    ins, labels = parse(text)
    if not ins:
        return [], 0
    ranges, succ = blocks_of(ins, labels)
    state_in = {0: (False, None, frozenset())}
    work = [0]
    while work:
        k = work.pop()
        out = transfer(ins, *ranges[k], state_in[k])
        for t in succ[k]:
            m = merge(state_in.get(t), out)
            if m != state_in.get(t):
                state_in[t] = m
                work.append(t)
    found = []
    for k, (s, e) in enumerate(ranges):
        if k in state_in:
            transfer(ins, s, e, state_in[k], found)
    return found, len(ins)


def vregs(o):
    o = o.strip().split()[0] if o.strip() else ''
    m = re.match(r'^v\[(\d+):(\d+)\]$', o)
    if m:
        return set(range(int(m.group(1)), int(m.group(2)) + 1))
    m = re.match(r'^v(\d+)(\.[lh])?$', o)
    return {int(m.group(1))} if m else set()


def written_vgprs(op, ops, raw):
    out = set()
    halves = raw.split(';', 1)[0].split('//', 1)[0].split('::')
    if len(halves) == 2:   # VOPD: both halves write their first operand
        second = halves[1].strip().split(None, 1)
        if len(second) == 2:
            out |= vregs(second[1].split(',')[0])
        ops = [halves[0].strip().split(None, 1)[1].split(',')[0]] if ' ' in halves[0].strip() else ops
    if not ops:
        return out
    mem = op.startswith(('buffer_', 'global_', 'scratch_', 'flat_', 'ds_', 'image_'))
    if mem:
        if op.startswith('ds_'):
            dst = 'rtn' in op or 'load' in op or 'read' in op or 'permute' in op or 'swizzle' in op
        elif 'atomic' in op:
            dst = ' glc' in raw
        else:
            dst = 'load' in op or op.startswith('image_sample') or op.startswith('image_gather')
        if dst:
            out |= vregs(ops[0])
    elif op.startswith('v_') and not op.startswith(('v_cmp', 'v_readlane', 'v_readfirstlane')):
        out |= vregs(ops[0])
    return out


def undefined_reads(text):
    """v_wmma / v_permlane operands that some path reaches without ever writing them (VGPRs v0-v2 are set at launch).
    A value chosen between a load and a constant that the compiler dropped shows up here: the load's registers are
    then written on one path only."""
    ins, labels = parse(text)
    if not ins:
        return []
    ranges, succ = blocks_of(ins, labels)

    def run(s, e, d, report=None):
        d = set(d)
        for i in range(s, e):
            n, op, ops, raw = ins[i]
            if report is not None and op.startswith(FLAG):
                srcs = ops[1:4] if op.startswith(('v_wmma', 'v_swmmac')) else ops[1:2]
                miss = set()
                for o in srcs:
                    miss |= vregs(o) - d
                if miss:
                    report.append((n, raw, sorted(miss)))
            d |= written_vgprs(op, ops, raw)
        return frozenset(d)

    din = {0: frozenset({0, 1, 2})}
    work = [0]
    while work:
        k = work.pop()
        out = run(*ranges[k], din[k])
        for t in succ[k]:
            m = out if t not in din else din[t] & out
            if m != din.get(t):
                din[t] = m
                work.append(t)
    found = []
    for k, (s, e) in enumerate(ranges):
        if k in din:
            run(s, e, din[k], found)
    return found


def fi_bit(raw):
    m = re.search(r'op_sel:\[(\d)', raw)
    return bool(m and m.group(1) == '1') or ' fi' in raw.lower()


def main():
    detail = '--detail' in sys.argv
    files = [a for a in sys.argv[1:] if not a.startswith('--')]
    total = 0
    for f in files:
        text = open(f, encoding='utf-8', errors='replace').read()
        found, n = scan(text)
        name = f.replace('\\', '/').split('/')[-1]
        allw = sum(1 for l in text.splitlines() if re.match(r'^\s*v_wmma', l))
        wm = [x for x in found if x[1].startswith(('v_wmma', 'v_swmmac'))]
        pl = [x for x in found if not x[1].startswith(('v_wmma', 'v_swmmac'))]
        nofi = sum(1 for x in pl if not fi_bit(x[2]))
        und = undefined_reads(text)
        total += len(found) + len(und)
        print(f'{name}: {n} instructions, {allw} v_wmma; masked: {len(wm)} v_wmma, {len(pl)} permlane'
              f' ({nofi} without FI); operands unwritten on some path: {len(und)}')
        if detail:
            for line, op, raw, origin in found:
                print(f'    line {line}: {raw}    <- partial since line {origin}')
            for line, raw, miss in und:
                print(f'    line {line}: {raw}    <- v{miss} not written on every path')
    return total


if __name__ == '__main__':
    main()
