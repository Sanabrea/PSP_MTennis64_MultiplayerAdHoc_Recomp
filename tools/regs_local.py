#!/usr/bin/env python3
"""Rewrites one N64Recomp output file (funcs_N.c) for the PSP's 32-bit CPU.

N64Recomp keeps every MIPS register in the context struct as a 64-bit value (ctx->rN). On a 32-bit
CPU each access then costs two loads or stores, and because the registers live in memory the
compiler cannot keep them in its own registers across the game's RDRAM stores (any store may alias).

This rewrite, per function:
  * N64 registers become local variables, 32-bit (uint32_t) unless the function really uses 64-bit
    registers (only 11 of 2197 do: long-long helpers and two copy/fill routines, recognised from the
    original MIPS mnemonics in the comments). Those keep 64-bit locals (include/mode64_begin.h).
  * The callee and the runtime read and write registers through ctx, so before every call and
    return the locals written since the last call are stored to ctx, and after every call the
    locals read later are loaded again. Both sets come from a data-flow analysis over the
    function's gotos, if blocks and jump tables (registers written since the last sync on some path;
    registers live after the call), so this costs only what is needed. The MIPS o32 ABI never keeps
    a 64-bit value in a register across a call, so ctx itself is 32-bit.
  * FPU registers get the same treatment (local `fpr` unions; a register the function only uses as a
    32-bit float or word syncs only its low word). Functions that reach odd FPU registers through
    ctx->f_odd keep theirs in ctx.
  * Loads and stores relative to $sp skip the TLB check (MEM_SW and friends, include/recomp.h): the
    game's stack is always in KSEG0. The function checks $sp once on entry (MT_SP_CHECK); functions
    that set $sp to anything but $sp plus a constant keep the normal accesses.
  * Signed and unsigned 32-bit divisions become plain 32-bit divisions with the N64's results for a
    zero divisor (N64Recomp emits a 64-bit division: a slow libgcc call on the PSP).

  * A few hot float routines are replaced by native C (NATIVE below, src/native_math.c): the
    transformed original stays as func_X_orig (the native version falls back to it for pointers
    outside KSEG0) and func_X calls mt_native_X.

The result must leave the game's RAM byte for byte as the untransformed build does (Makefile:
make host XFORM=0, then compare the RDRAM hash lines of two runs).

usage: regs_local.py in.c out.c [--no-native] [-v]
"""
import re
import sys

# Routines with a native version in src/native_math.c (same float operations in the same order).
NATIVE = {'func_80046B60', 'func_80046A00', 'func_80046EC0', 'func_80046F20', 'func_80046D80',
          'func_80046A60', 'func_800385B4', 'func_80032BB0', 'func_80039DE8', 'func_8003A128'}

D64 = {'ld', 'sd', 'ldl', 'ldr', 'sdl', 'sdr', 'lld', 'scd', 'dadd', 'daddi', 'daddiu', 'daddu',
       'dsub', 'dsubu', 'dsll', 'dsll32', 'dsllv', 'dsrl', 'dsrl32', 'dsrlv', 'dsra', 'dsra32',
       'dsrav', 'dmult', 'dmultu', 'ddiv', 'ddivu', 'dmfc1', 'dmtc1'}

FUNC_RE = re.compile(r'^RECOMP_FUNC void (\w+)\(uint8_t\* rdram, recomp_context\* ctx\) \{\n(.*?)\n;\}\n', re.S | re.M)
CALL_RE = re.compile(r'^(\s*)(?:[A-Za-z_]\w*|LOOKUP_FUNC\([^;]*\))\(rdram, ctx\);\s*$')
RET_RE = re.compile(r'^(\s*)return;\s*$')
DIV_RE = re.compile(r'lo = S32\(S64\(S32\((.+?)\)\) / S64\(S32\((.+?)\)\)\); hi = S32\(S64\(S32\(\1\)\) % S64\(S32\(\2\)\)\);')
DIVU_RE = re.compile(r'lo = S32\(U32\((.+?)\) / U32\((.+?)\)\); hi = S32\(U32\(\1\) % U32\(\2\)\);')
LABEL_RE = re.compile(r'^\s*(\w+):\s*$')
IF_RE = re.compile(r'^if \(.*\) \{$')
SWITCH_RE = re.compile(r'^switch \(.*\) \{$')
CASE_RE = re.compile(r'^case \d+: goto (\w+); break;$')
GOTO_RE = re.compile(r'^goto (\w+);$')
ASSIGN_RE = re.compile(r'(?:^|;)\s*r(\d+)\s*=(?!=)')
FASSIGN_RE = re.compile(r'(?:^|[;{])\s*f(\d+)\.(\w+)\s*([-+*/]?)=(?!=)')
FACCESS_RE = re.compile(r'\bf(\d+)\.(\w+)')
FP = 32                                         # bit of FPU register N in the masks: FP + N
DECL = ('    uint64_t hi = 0, lo = 0, result = 0;', '    int c1cs = 0;')

SP_ADD_RE = re.compile(r'(?<![>\w.])r29 = ADD32\(r29, -?(?:0[xX][0-9A-Fa-f]+|\d+)\);')
SP_RELOAD_RE = re.compile(r'(?<![>\w.])r29 = ctx->r29;')
SP_SET_RE = re.compile(r'(?<![>\w.])r29\s*=(?!=)')
SP_OK_RE = re.compile(r'(?<![>\w.])r29 = (?:ADD32\(r29, -?(?:0[xX][0-9A-Fa-f]+|\d+)\)|ctx->r29)\s*[;,]')
OFF = r'-?(?:0[xX][0-9A-Fa-f]+|\d+)'
SP_MEM_RE = re.compile(r'\bMEM_(W|H|HU|B|BU)\((?:r29, (' + OFF + r')|(' + OFF + r'), r29)\)')
SP_SD_RE = re.compile(r'\bSD\(([\w.>-]+), (' + OFF + r'), r29\)')
SP_LD_RE = re.compile(r'\bLD\((?:r29, (' + OFF + r')|(' + OFF + r'), r29)\)')

stats = {'funcs': 0, 'sp_funcs': 0, 'sp_accesses': 0, 'sp_kept': 0, 'mode64': 0, 'calls': 0, 'divs': 0, 'stores': 0, 'loads': 0, 'fp_funcs': 0, 'fp_kept': 0}


def transform(name, body):
    lines = body.split('\n')
    if tuple(lines[:2]) != DECL:
        raise SystemExit(f'{name}: unexpected declarations {lines[:2]!r}')
    mnems = set(re.findall(r'// 0x[0-9A-F]+: (\w+)', body))
    mode64 = bool(mnems & D64)
    if re.search(r'(?<![>\w])r\d+\b', re.sub(r'//.*', '', body)):
        raise SystemExit(f'{name}: an identifier rN already exists')
    if '&ctx->r' in body or 'ctx->r0' in body:
        raise SystemExit(f'{name}: register taken by address or r0 used')

    code = [re.sub(r'ctx->r(\d+)', r'r\1', l) if not l.lstrip().startswith('//') else l for l in lines[2:]]

    # FPU registers: locals unless the function reaches odd registers through ctx->f_odd
    nc = '\n'.join(l for l in code if not l.lstrip().startswith('//'))
    fp_local = 'ctx->f' in nc and 'f_odd' not in nc and '&ctx->f' not in nc
    if fp_local:
        if re.search(r'(?<![>\w.])f\d+\b', nc):
            raise SystemExit(f'{name}: an identifier fN already exists')
        if re.search(r'ctx->f\d+(?!\d)(?!\.(fl|fh|u32l|u32h|d|u64)\b)', nc):
            raise SystemExit(f'{name}: FPU register used without a known member')
        code = [re.sub(r'ctx->f(\d+)\.', r'f\1.', l) if not l.lstrip().startswith('//') else l for l in code]
        stats['fp_funcs'] += 1
    elif 'ctx->f' in nc:
        stats['fp_kept'] += 1
    fused = sorted({int(x) for l in code if not l.lstrip().startswith('//') for x, _ in FACCESS_RE.findall(l)}) if fp_local else []
    wide = {int(x) for l in code if not l.lstrip().startswith('//') for x, m in FACCESS_RE.findall(l)
            if m in ('d', 'u64', 'fh', 'u32h')} if fp_local else set()
    used = sorted({int(n) for l in code if not l.lstrip().startswith('//') for n in re.findall(r'\br(\d+)\b', l)})
    written = sorted({int(n) for l in code if not l.lstrip().startswith('//')
                      for n in re.findall(r'\br(\d+)\s*=(?!=)', l)})

    if not mode64:
        new = []
        for l in code:
            l2 = DIV_RE.sub(r'MT_DIV32(\1, \2);', l)
            l2 = DIVU_RE.sub(r'MT_DIVU32(\1, \2);', l2)
            if l2 != l:
                stats['divs'] += 1
            new.append(l2)
        code = new

    def fsync(x, to_ctx):
        m = 'u64' if x in wide else 'u32l'
        return f'ctx->f{x}.{m} = f{x}.{m};' if to_ctx else f'f{x}.{m} = ctx->f{x}.{m};'
    if mode64:
        gload = lambda n: f'r{n} = (int32_t)ctx->r{n};'
        gstore = lambda n: f'ctx->r{n} = (uint32_t)r{n};'
        decl = ['    uint64_t hi = 0, lo = 0, result = 0;', '    int c1cs = 0;', '    uint8_t* const mt_rb = rdram - 0x80000000u;']
        if used:
            decl.append('    uint64_t ' + ', '.join(f'r{n} = (int32_t)ctx->r{n}' for n in used) + ';')
    else:
        gload = lambda n: f'r{n} = ctx->r{n};'
        gstore = lambda n: f'ctx->r{n} = r{n};'
        decl = ['    uint32_t hi = 0, lo = 0;', '    uint64_t result = 0;', '    int c1cs = 0;', '    uint8_t* const mt_rb = rdram - 0x80000000u;']
        if used:
            decl.append('    uint32_t ' + ', '.join(f'r{n} = ctx->r{n}' for n in used) + ';')
    load = lambda x: gload(x) if x < FP else fsync(x - FP, False)
    store = lambda x: gstore(x) if x < FP else fsync(x - FP, True)
    # ---- data flow over the function's control flow graph (one node per line) ----
    n = len(code)
    labels = {}
    for i, l in enumerate(code):
        m = LABEL_RE.match(l)
        if m:
            labels[m.group(1)] = i
    succ = [[] for _ in range(n)]
    kind = ['stmt'] * n
    stack = []
    for i, l in enumerate(code):
        t = l.strip()
        if t.startswith('//') or not t:
            succ[i] = [i + 1]
            continue
        if IF_RE.match(t) or SWITCH_RE.match(t):
            stack.append(i)
            kind[i] = 'switch' if t.startswith('switch') else 'if'
            continue
        if t == '}':
            o = stack.pop()
            if kind[o] == 'if':
                succ[o] = [o + 1, i]
            succ[i] = [i + 1]
            continue
        m = CASE_RE.match(t)
        if m:
            succ[i] = [labels[m.group(1)]]
            succ[stack[-1]].append(labels[m.group(1)])
            continue
        if t.startswith('default: switch_error('):
            succ[i] = []
            continue
        m = GOTO_RE.match(t)
        if m:
            succ[i] = [labels[m.group(1)]]
            continue
        if RET_RE.match(l):
            kind[i] = 'ret'
            continue
        if CALL_RE.match(l):
            kind[i] = 'call'
        succ[i] = [i + 1]
    if stack:
        raise SystemExit(f'{name}: unbalanced braces')
    END = n                                     # falling off the end: a return
    succ = [[j if j < n else END for j in ss] for ss in succ] + [[]]
    kind.append('ret')
    uses = [0] * (n + 1)
    defs = [0] * (n + 1)                        # written (the local becomes dirty)
    kills = [0] * (n + 1)                       # written whole (the old value is dead)
    for i, l in enumerate(code):
        t = l.strip()
        if t.startswith('//'):
            continue
        targets = [int(x) for x in ASSIGN_RE.findall(t)]
        allr = [int(x) for x in re.findall(r'\br(\d+)\b', t)]
        for x in targets:
            defs[i] |= 1 << x
            kills[i] |= 1 << x
            allr.remove(x)
        for x in allr:
            uses[i] |= 1 << x
        if fp_local:
            acc = [(int(x), m) for x, m in FACCESS_RE.findall(t)]
            for x, m, op in FASSIGN_RE.findall(t):
                x = int(x)
                acc.remove((x, m))
                defs[i] |= 1 << (FP + x)
                # a compound assignment reads the register; a 32-bit write to a register also used
                # as a double keeps the other half
                if op or (x in wide and m not in ('d', 'u64')):
                    uses[i] |= 1 << (FP + x)
                else:
                    kills[i] |= 1 << (FP + x)
            for x, _ in acc:
                uses[i] |= 1 << (FP + x)
    preds = [[] for _ in range(n + 1)]
    for i, ss in enumerate(succ):
        for j in ss:
            preds[j].append(i)
    # dirty: registers written since the last sync with ctx (forward, may)
    din = [0] * (n + 1)
    dout = [0] * (n + 1)
    changed = True
    while changed:
        changed = False
        for i in range(n + 1):
            d = 0
            for p in preds[i]:
                d |= dout[p]
            o = 0 if kind[i] == 'call' else d | defs[i]
            if d != din[i] or o != dout[i]:
                din[i], dout[i], changed = d, o, True
    # liveness of the locals (backward). A call or return reads the dirty locals (its stores); a
    # call redefines every local (the reloads after it).
    lin = [0] * (n + 1)
    lout = [0] * (n + 1)
    ALL = (1 << 64) - 1
    changed = True
    while changed:
        changed = False
        for i in range(n, -1, -1):
            o = 0
            for j in succ[i]:
                o |= lin[j]
            if kind[i] == 'call':
                li = din[i] | uses[i]
            elif kind[i] == 'ret':
                li = din[i] | uses[i]
            else:
                li = uses[i] | (o & ~kills[i] & ALL)
            if o != lout[i] or li != lin[i]:
                lout[i], lin[i], changed = o, li, True

    regs = lambda mask: [x for x in range(1, 64) if mask >> x & 1]
    fentry = [x - FP for x in regs(lin[0]) if x >= FP] if n else []
    entry = [x for x in regs(lin[0]) if x < FP] if n else []
    others = [x for x in used if x not in entry]
    t = 'uint64_t' if mode64 else 'uint32_t'
    if entry:
        decl.pop() if used else None  # the register line added above
        init = ', '.join((f'r{x} = (int32_t)ctx->r{x}' if mode64 else f'r{x} = ctx->r{x}') for x in entry)
        decl.append(f'    {t} {init}' + (', ' + ', '.join(f'r{x}' for x in others) if others else '') + ';')
    elif used:
        decl.pop()
        decl.append(f'    {t} ' + ', '.join(f'r{x}' for x in used) + ';')

    if fused:
        decl.append('    fpr ' + ', '.join(f'f{x}' for x in fused) + ';')
        if fentry:
            decl.append('    ' + ' '.join(fsync(x, False) for x in fentry))
    out = []
    for i, l in enumerate(code):
        ind = re.match(r'\s*', l).group(0)
        if kind[i] == 'call':
            stats['calls'] += 1
            st = regs(din[i])
            ld = regs(lout[i])
            stats['stores'] += len(st)
            stats['loads'] += len(ld)
            if st:
                out.append(ind + ' '.join(store(x) for x in st))
            out.append(l)
            if ld:
                out.append(ind + ' '.join(load(x) for x in ld))
            continue
        if kind[i] == 'ret':
            st = regs(din[i])
            if st:
                out.append(ind + ' '.join(store(x) for x in st))
        out.append(l)
    st = regs(din[n])
    if st:
        out.append('    ' + ' '.join(store(x) for x in st))   # falling off the end

    out = stack_accesses(decl, out)
    stats['funcs'] += 1
    stats['mode64'] += mode64
    text = f'RECOMP_FUNC void {name}(uint8_t* rdram, recomp_context* ctx) {{\n' + '\n'.join(decl + out) + '\n;}\n'
    if mode64:
        text = '#include "mode64_begin.h"\n' + text + '#include "mode64_end.h"\n'
    return text


def stack_accesses(decl, out):
    """$sp-relative loads and stores without the TLB check (see the docstring)."""
    body = '\n'.join(out)
    n = len(SP_MEM_RE.findall(body)) + len(SP_SD_RE.findall(body)) + len(SP_LD_RE.findall(body))
    if not n:
        return out
    every = '\n'.join(decl + out)
    if len(SP_SET_RE.findall(every)) != len(SP_OK_RE.findall(every)):
        stats['sp_kept'] += 1
        return out
    stats['sp_funcs'] += 1
    stats['sp_accesses'] += n
    res = ['    uint8_t* spb; MT_SP_CHECK(r29); MT_SP_SET(spb, r29);']
    for l in out:
        l = SP_MEM_RE.sub(lambda m: f'MEM_S{m.group(1)}(spb, {m.group(2) or m.group(3)})', l)
        l = SP_SD_RE.sub(r'SD_SP(\1, \2, spb)', l)
        l = SP_LD_RE.sub(lambda m: f'LD_SP({m.group(1) or m.group(2)}, spb)', l)
        l = SP_ADD_RE.sub(r'\g<0> MT_SP_SET(spb, r29);', l)
        l = SP_RELOAD_RE.sub(r'\g<0> MT_SP_RELOAD(r29); MT_SP_SET(spb, r29);', l)
        res.append(l)
    return res


def main():
    src, dst = sys.argv[1], sys.argv[2]
    if '--no-native' in sys.argv:     # Makefile NATIVE=0: A/B builds without src/native_math.c
        NATIVE.clear()
    s = open(src).read()
    pieces, pos = [], 0
    for m in FUNC_RE.finditer(s):
        pieces.append(s[pos:m.start()])
        name = m.group(1)
        if name in NATIVE:
            pieces.append(transform(name + '_orig', m.group(2)))
            pieces.append(f'RECOMP_FUNC void {name}(uint8_t* rdram, recomp_context* ctx) {{\n'
                          f'    void mt_native_{name[5:]}(uint8_t*, recomp_context*);\n'
                          f'    mt_native_{name[5:]}(rdram, ctx);\n;}}\n')
            stats['native'] = stats.get('native', 0) + 1
        else:
            pieces.append(transform(name, m.group(2)))
        pos = m.end()
    pieces.append(s[pos:])
    if s.count('RECOMP_FUNC void ') != stats['funcs']:
        raise SystemExit(f'{src}: {s.count("RECOMP_FUNC void ")} functions, {stats["funcs"]} transformed')
    open(dst, 'w').write(''.join(pieces))
    if '-v' in sys.argv:
        print(src, stats)


if __name__ == '__main__':
    main()
