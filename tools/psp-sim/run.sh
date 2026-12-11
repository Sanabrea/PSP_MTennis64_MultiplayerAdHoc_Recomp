#!/bin/bash
# The PSP's speed and smoothness, simulated on the Mac: four scenes played in real time (paced
# from the VI given, as on the PSP), each drawn task taking what the PSP's renderer takes for its
# own work (src/psp_cost.h, fitted on PSP logs) and each game frame 10 ms of game CPU, with the
# PSP's frame skip (MT_FRAMESKIP=auto). Compared with tools/psp-sim/standard.txt: the speed,
# frames shown and smoothness the user approved on the PSP (build 44ee5fa, 2026-12-11). Anything
# added (audio, shadows, ad hoc) must keep every scene at the standard or better.
#   tools/psp-sim/run.sh OUT_DIR           check against the standard
#   tools/psp-sim/run.sh OUT_DIR --write   write the standard from this run (only for a build the
#                                          user approved on the PSP)
set -u
here="$(cd "$(dirname "$0")" && pwd)"
port="$(cd "$here/../.." && pwd)"
out="${1:?usage: run.sh OUT_DIR [--write]}"
mode="${2:-check}"
rom="${MT_ROM:-$port/../Mario Tennis (USA).z64}"
bin="$port/build/host/mt_host"
mc="$port/tools/mac-check"
mkdir -p "$out"

bowser="$(cat "$mc/press-bowser.txt")"
for v in $(seq 11700 240 12000); do bowser="$bowser,$v:8000,$((v+6)):0,$((v+40)):8000,$((v+46)):0"; done

run() {   # scene seconds paced_from press
    mkdir -p "$out/$1"
    MT_DIR="$out/$1" MT_SECONDS="$2" MT_PACED="$3" MT_FRAMESKIP=auto MT_GFX_SLOW="${PSP_SLOW:-psp}" MT_PRESS="$4" MT_ROM="$rom" \
        "$bin" >"$out/$1/stdout.txt" 2>&1
    echo $? >"$out/$1/exit.txt"
}
# the VS screen and a match; the Bowser Stage with power shots; Ring Shot; Piranha Challenge
run exhibition 260 12000 "$(cat "$mc/press-exhibition.txt")" &
run bowser 203 10200 "$bowser" &
run ringshot 226 10800 "$(cat "$mc/press-ringshot.txt")" &
run piranha 210 9600 "$(cat "$mc/press-piranha.txt")" &
wait
python3 -I "$here/judge.py" "$out" "$here/standard.txt" "$mode"
