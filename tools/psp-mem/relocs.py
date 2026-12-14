"""The PSP's loader pairs each R_MIPS_HI16 relocation with the next R_MIPS_LO16 in the list, so
every %hi must be followed in its own relocation section by the %lo of the same address
(same symbol). A pair split across sections (gcc -freorder-blocks-and-partition put the %lo in
.text.unlikely: e051f52, 2026-12-14) loads wrong addresses on the PSP only: garbage strings,
wrong textures, a frozen PSP. Mac runs cannot show it.
   relocs.py READELF OBJ...   exit 1 if any object has a HI16 with no matching LO16 after it"""
import subprocess, sys

def check(readelf, path):
    out = subprocess.run([readelf, '-rW', path], capture_output=True, text=True).stdout
    bad = []
    sec = None; pending = []
    def close():
        for off, sym in pending: bad.append((sec, off, sym, 'no LO16 after it in the section'))
    for line in out.splitlines():
        if line.startswith('Relocation section'):
            close(); pending = []
            sec = line.split("'")[1]
            continue
        p = line.split()
        if len(p) < 3 or not p[2].startswith('R_MIPS_'):
            continue
        typ, sym = p[2], (p[4] if len(p) > 4 else '')
        if typ == 'R_MIPS_HI16':
            if pending and pending[-1][1] != sym:
                for off, s in pending: bad.append((sec, off, s, 'followed by the HI16 of ' + sym))
                pending = []
            pending.append((p[0], sym))
        elif typ == 'R_MIPS_LO16':
            if pending:
                if any(s != sym for _, s in pending):
                    for off, s in pending: bad.append((sec, off, s, 'paired with the LO16 of ' + sym))
                pending = []
    close()
    return bad

def main():
    readelf, objs = sys.argv[1], sys.argv[2:]
    n = 0
    for o in objs:
        for sec, off, sym, why in check(readelf, o):
            n += 1
            if n <= 20: print('  %s %s +%s %s: %s' % (o, sec, off, sym, why))
    if n:
        print('PSP RELOCATIONS BROKEN: %d HI16 relocations without their LO16 (wrong addresses on the PSP)' % n)
        sys.exit(1)
    print('PSP relocations paired (%d objects)' % len(objs))

main()
