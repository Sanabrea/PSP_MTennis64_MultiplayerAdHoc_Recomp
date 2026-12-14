#!/usr/bin/env python3
# The PSP's code for one function's hot loop, counted from its object file: the Mac cannot time
# PSP-only costs (psp-sim prices no vertex), so a change to a hot loop is compared here with the
# build before it (2026-12-14: d8321ce passed every Mac gate and its vertex loop read 6 values
# from the stack again for every vertex, the PSP's vertex phase 12-19% slower a vertex).
#   python3 -I tools/psp-codegen/loopstat.py OBJ FUNCTION [MARKER]
# The innermost loop around the first instruction whose name starts with MARKER (default vtfm4,
# the VFPU's transform), and every loop of the function under 120 instructions.
import re, subprocess, sys, os
obj, fn = sys.argv[1], sys.argv[2]
marker = sys.argv[3] if len(sys.argv) > 3 else 'vtfm4'
dump = os.path.expanduser('~/pspdev/bin/psp-objdump')
out = subprocess.run([dump, '-d', '--no-show-raw-insn', obj], capture_output=True, text=True).stdout
lines = []; on = False
for l in out.splitlines():
    m = re.match(r'^([0-9a-f]+) <(.*)>:', l)
    if m: on = m.group(2) == fn; continue
    if not on: continue
    m = re.match(r'\s*([0-9a-f]+):\s+(\S+)\s*(.*)', l)
    if m: lines.append((int(m.group(1), 16), m.group(2), m.group(3)))
if not lines: sys.exit('%s not in %s' % (fn, obj))
loops = set()
for a, op, args in lines:
    if op.startswith('b') or op == 'j':
        m = re.search(r'([0-9a-f]+) <', args)
        if m and int(m.group(1), 16) < a: loops.add((int(m.group(1), 16), a))
def stat(t, b):
    body = [x for x in lines if t <= x[0] <= b + 4]
    ld = [x for x in body if x[1] in ('lw', 'lwc1', 'lh', 'lhu', 'lb', 'lbu', 'lv.q', 'lv.s')]
    return '%x-%x: %3d instructions, %2d loads (%d from the stack), %2d stores, %2d FPU compares, %2d min/max, %2d conversions' % (
        t, b, len(body), len(ld), sum(1 for x in ld if '(sp)' in x[2]), sum(1 for x in body if x[1] in ('sw', 'swc1', 'sh', 'sb', 'sv.q', 'sv.s')),
        sum(1 for x in body if x[1].startswith('c.')), sum(1 for x in body if x[1] in ('min', 'max')), sum(1 for x in body if x[1].startswith('cvt')))
mk = [a for a, op, _ in lines if op.startswith(marker)]
if mk:
    inner = [l for l in loops if l[0] <= mk[0] <= l[1]]
    if inner: print('loop around the first %s: %s' % (marker, stat(*min(inner, key=lambda x: x[1] - x[0]))))
print('%s: %d instructions; loops:' % (fn, len(lines)))
for t, b in sorted(loops):
    if sum(1 for x in lines if t <= x[0] <= b + 4) <= 120: print('   ' + stat(t, b))
