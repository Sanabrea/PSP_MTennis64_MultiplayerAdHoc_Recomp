#!/bin/bash
# The PSP's memory, checked on the Mac before any PSP build is sent: the EBOOT's own size (code,
# data, static tables: psp-size of mt.elf) against the build whose free memory the PSP logged
# (reference.txt), so the free memory while playing is known before the PSP runs it. The big
# blocks (N64 RAM 4160 KB, ROM cache 2048 KB, texture cache 2048 KB, CPU images 768 KB, one frame 512 KB) are the same
# in every build; anything new that is allocated at run time must be added to reference.txt.
#   tools/psp-mem/check.sh [ELF]     default build/psp/mt.elf
set -u
here="$(cd "$(dirname "$0")" && pwd)"
port="$(cd "$here/../.." && pwd)"
elf="${1:-$port/build/psp/mt.elf}"
size="$HOME/pspdev/bin/psp-size"
nm="$HOME/pspdev/bin/psp-nm"
read -r _ ref_elf ref_free min_free <<<"$(grep -v '^#' "$here/reference.txt" | head -1)"
total=$("$size" "$elf" | awk 'NR==2 {print $4}')
free=$(( ref_free - (total - ref_elf) / 1024 ))
printf 'EBOOT code+data+static: %d KB (reference build %d KB, %+d KB)\n' $((total / 1024)) $((ref_elf / 1024)) $(((total - ref_elf) / 1024))
printf 'free memory on the PSP while playing: %d KB expected (reference build: %d KB measured; at least %d KB kept for ad hoc and safety)\n' "$free" "$ref_free" "$min_free"
echo "largest static blocks:"
"$nm" -S --size-sort "$elf" | awk '$3 ~ /^[bBdD]$/' | tail -8 | while read -r a s t n; do printf '   %6d KB  %s\n' $((16#$s / 1024)) "$n"; done
if [ "$free" -ge "$min_free" ]; then echo "PSP MEMORY OK"; else echo "PSP MEMORY OVER THE LIMIT"; exit 1; fi
