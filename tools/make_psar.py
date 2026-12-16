#!/usr/bin/env python3
"""DATA.PSAR for the EBOOT (read by src/rom.c).

  MTENPSAR | u32 count | count x { char tag[4]; u32 off; u32 size } | payloads (16-byte aligned)
  ROM1 = the ROM, any byte order (personal builds only: never distribute the result)
  CRC1 = u32 CRC32 of the ROM in .z64 order, computed here so the PSP does not have to read
         all 16 MiB from the Memory Stick at every start to check it
  MEK1 = mt_me.prx, the kernel module that starts the Media Engine (src/plat_psp.c loads it from
         here: the EBOOT is the only file to copy)

usage: make_psar.py [--rom game.z64] [--mek mt_me.prx] -o data.psar
"""
import argparse, struct, zlib

ap = argparse.ArgumentParser()
ap.add_argument('--rom')
ap.add_argument('--mek')
ap.add_argument('-o', required=True)
a = ap.parse_args()
entries = []
if a.rom:
    rom = open(a.rom, 'rb').read()
    entries.append((b'ROM1', rom))
    w = rom[:4]
    if w == b'\x37\x80\x40\x12':            # v64: bytes swapped in pairs
        z = bytearray(rom); z[0::2], z[1::2] = rom[1::2], rom[0::2]
    elif w == b'\x40\x12\x37\x80':          # n64: little-endian words
        z = bytearray(len(rom))
        for k in range(4): z[k::4] = rom[3 - k::4]
    else:
        z = rom
    crc = zlib.crc32(bytes(z)) & 0xFFFFFFFF
    entries.append((b'CRC1', struct.pack('<I', crc)))
    print('ROM CRC32 %08X' % crc)
if a.mek:
    entries.append((b'MEK1', open(a.mek, 'rb').read()))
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
