#!/usr/bin/env python3
"""Reads prof.txt from a profiling build (src/prof.c) and prints where the game's CPU time went.

usage: prof_report.py prof.txt build/psp-prof/mt.elf [top]
       prof_report.py run-dir/prof.txt build/host-prof/mt_host [top]
       prof_report.py prof.txt mt.elf [top] --compare other-prof.txt other-mt.elf

Addresses are matched to the symbol table of the build that made prof.txt (the anchor line, the
runtime address of prof_start, gives the load offset). Self time is the function itself plus the
runtime and libgcc code it calls (soft double float, TLB, ROM reads); inclusive time adds the game
functions below it.

Newer prof.txt files also have a "window" section: only the first match of the title demo
(VI 1500-2100), the same game work in every run where nobody touches the controls, with call
counts. --compare puts two builds' windows side by side (samples are 1 ms each).
"""
import os
import re
import subprocess
import sys


def symbols(binary):
    nm = os.path.expanduser('~/pspdev/bin/psp-nm') if binary.endswith('.elf') else 'nm'
    out = subprocess.run([nm, '-n', binary], capture_output=True, text=True, check=True).stdout
    syms = {}
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 3 and parts[1] in 'tTwW':
            name = parts[2]
            if not binary.endswith('.elf') and name.startswith('_'):
                name = name[1:]               # macOS prefixes C symbols with an underscore
            syms[int(parts[0], 16)] = name
    return syms


def load(prof, binary):
    """-> header text, {section: {name: [self, incl, calls]}}, {section: game samples}, window header"""
    text = open(prof).read()
    anchor = int(re.search(r'# anchor prof_start (?:0x)?([0-9a-fA-F]+)', text).group(1), 16)
    syms = symbols(binary)
    by_name = {v: k for k, v in syms.items()}
    base = anchor - by_name['prof_start']
    sections, game, section, whead = {}, {}, 'all', ''
    game['all'] = int(re.search(r'game (\d+)', text).group(1))
    for line in text.splitlines():
        m = re.match(r'# section (\w+)', line)
        if m:
            section = m.group(1)
            g = re.search(r'game (\d+)', line)
            if g:
                game[section] = int(g.group(1))
                whead = line[2:]
            continue
        if line.startswith('# window threads'):
            whead += '\n' + line[2:]
        if line.startswith('#') or not line.strip():
            continue
        f = line.split()
        addr = int(f[0], 16) - base
        name = syms.get(addr, f'?{addr:08x}')
        vals = [int(x) for x in f[1:]] + [0, 0, 0]
        sections.setdefault(section, {})[name] = vals[:3]
    return text.split('# anchor')[0].strip(), sections, game, whead


def table(rows, total, key, title, top, calls=False):
    print(f'\n{title}, % of {total} game samples:')
    for name, v in sorted(rows.items(), key=lambda r: -r[1][key])[:top]:
        extra = ''
        if calls and v[2]:
            extra = f'  {v[2]:8d} calls  {1000.0 * v[key] / v[2]:8.1f} us/call'
        print(f'  {100.0 * v[key] / max(total, 1):5.1f}%  {v[key]:7d}  {name}{extra}')


def main():
    args = sys.argv[1:]
    cmp = None
    if '--compare' in args:
        i = args.index('--compare')
        cmp = args[i + 1:i + 3]
        args = args[:i]
    prof, binary = args[0], args[1]
    top = int(args[2]) if len(args) > 2 else 40
    head, secs, game, whead = load(prof, binary)
    if cmp:
        _, secs2, game2, whead2 = load(*cmp)
        a, b = secs.get('window', {}), secs2.get('window', {})
        print(f'first match (VI 1500-2100), self samples (1 ms):\n  A = {prof}: {whead}\n  B = {cmp[0]}: {whead2}')
        print(f'\n       A      B   B-A   calls A  calls B')
        names = sorted(set(a) | set(b), key=lambda n: -max(a.get(n, [0])[0], b.get(n, [0])[0]))[:top]
        for n in names:
            x, y = a.get(n, [0, 0, 0]), b.get(n, [0, 0, 0])
            print(f'  {x[0]:6d} {y[0]:6d} {y[0] - x[0]:+5d}  {x[2]:8d} {y[2]:8d}  {n}')
        return
    print(head)
    rows = secs.get('all', {})
    table(rows, game['all'], 0, 'self time (the function plus the runtime/libgcc code it calls)', top)
    table(rows, game['all'], 1, 'inclusive time (with the game functions it calls)', top)
    if 'window' in secs:
        print('\n' + '=' * 24 + ' first match of the title demo only ' + '=' * 24)
        print(whead)
        table(secs['window'], game['window'], 0, 'self time', top, calls=True)
        table(secs['window'], game['window'], 1, 'inclusive time', top, calls=True)


if __name__ == '__main__':
    main()
