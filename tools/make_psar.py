#!/usr/bin/env python3
"""DATA.PSAR for the EBOOT (read by src/rom.c).

  MTENPSAR | u32 count | count x { char tag[4]; u32 off; u32 size } | payloads (16-byte aligned)
  ROM1 = the ROM, any byte order (personal builds only: never distribute the result)

usage: make_psar.py [--rom game.z64] -o data.psar
"""
import argparse, struct

ap = argparse.ArgumentParser()
ap.add_argument('--rom')
ap.add_argument('-o', required=True)
a = ap.parse_args()
entries = []
if a.rom:
    entries.append((b'ROM1', open(a.rom, 'rb').read()))
hdr_len = 8 + 4 + 12 * len(entries)
off = (hdr_len + 15) & ~15
table = b''
payload = b''
for tag, data in entries:
    table += struct.pack('<4sII', tag, off + len(payload), len(data))
    payload += data + b'\0' * (-len(data) % 16)
out = b'MTENPSAR' + struct.pack('<I', len(entries)) + table
out += b'\0' * (off - len(out)) + payload
open(a.o, 'wb').write(out)
print('wrote %s: %d entries, %d bytes' % (a.o, len(entries), len(out)))
