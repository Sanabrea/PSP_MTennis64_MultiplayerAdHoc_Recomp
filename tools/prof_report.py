#!/usr/bin/env python3
"""Reads prof.txt from a profiling build (src/prof.c) and prints where the game's CPU time went.

usage: prof_report.py prof.txt build/psp-prof/mt.elf [top]
       prof_report.py run-dir/prof.txt build/host-prof/mt_host [top]

Addresses are matched to the symbol table of the build that made prof.txt (the anchor line, the
runtime address of prof_start, gives the load offset). Self time is the function itself plus the
runtime and libgcc code it calls (soft double float, TLB, ROM reads); inclusive time adds the game
functions below it.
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


def main():
    prof, binary = sys.argv[1], sys.argv[2]
    top = int(sys.argv[3]) if len(sys.argv) > 3 else 40
    text = open(prof).read()
    anchor = int(re.search(r'# anchor prof_start (?:0x)?([0-9a-fA-F]+)', text).group(1), 16)
    syms = symbols(binary)
    by_name = {v: k for k, v in syms.items()}
    base = anchor - by_name['prof_start']
    game = int(re.search(r'game (\d+)', text).group(1))
    rows = []
    for line in text.splitlines():
        if line.startswith('#') or not line.strip():
            continue
        a, s, i = line.split()
        addr = int(a, 16) - base
        name = syms.get(addr, f'?{addr:08x}')
        rows.append((name, int(s), int(i)))
    print(text.split('# anchor')[0].strip())
    print(f'\nself time (the function plus the runtime/libgcc code it calls), % of {game} game samples:')
    for name, s, i in sorted(rows, key=lambda r: -r[1])[:top]:
        print(f'  {100.0 * s / game:5.1f}%  {s:7d}  {name}')
    print('\ninclusive time (with the game functions it calls):')
    for name, s, i in sorted(rows, key=lambda r: -r[2])[:top]:
        print(f'  {100.0 * i / game:5.1f}%  {i:7d}  {name}')


if __name__ == '__main__':
    main()
