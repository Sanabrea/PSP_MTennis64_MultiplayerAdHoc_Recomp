#!/bin/bash
# The PSP's speed and smoothness, simulated on the Mac: every mode played in real time (paced from
# the VI given, as on the PSP), each drawn task taking what the PSP's renderer takes for its own work
# (src/psp_cost.h, fitted on PSP logs), each game frame 10 ms of game CPU, the audio's Media Engine
# and main-CPU time as fitted on the PSP's log (src/audio.c), with the PSP's frame skip
# (MT_FRAMESKIP=auto). Compared with tools/psp-sim/standard.txt: the speed, frames shown and
# smoothness the user approved on the PSP (build 44ee5fa, 2026-12-11; doubles and cup from 9cc7098,
# the last build without audio, which the user found smooth in every mode). Anything added (audio,
# shadows, ad hoc) must keep every scene at the standard, and the audio must leave the Media Engine
# its margin (judge.py).
#   tools/psp-sim/run.sh OUT_DIR           check against the standard
#   tools/psp-sim/run.sh OUT_DIR --write   write the standard from this run (only for a build the
#                                          user approved on the PSP)
#   MT_BIN=path  another build of mt_host (e.g. an older commit's, for its numbers)
#   SCENES="a b" only these scenes
set -u
here="$(cd "$(dirname "$0")" && pwd)"
port="$(cd "$here/../.." && pwd)"
out="${1:?usage: run.sh OUT_DIR [--write]}"
mode="${2:-check}"
rom="${MT_ROM:-$port/../Mario Tennis (USA).z64}"
bin="${MT_BIN:-$port/build/host/mt_host}"
mc="$port/tools/mac-check"
mkdir -p "$out"

bowser="$(cat "$mc/press-bowser.txt")"
for v in $(seq 11700 240 12000); do bowser="$bowser,$v:8000,$((v+6)):0,$((v+40)):8000,$((v+46)):0"; done

run() {   # scene seconds paced_from press [shots]
    mkdir -p "$out/$1"
    MT_DIR="$out/$1" MT_SECONDS="$2" MT_PACED="$3" MT_FRAMESKIP=auto MT_GFX_SLOW="${PSP_SLOW:-psp}" MT_PRESS="$4" MT_SHOTS="${5:-}" MT_ROM="$rom" \
        "$bin" >"$out/$1/stdout.txt" 2>&1
    echo $? >"$out/$1/exit.txt"
}
# Each scene: seconds, paced from VI, inputs. Four at a time (the Mac's performance cores), so the
# Mac's own speed never shows in the PSP's numbers.
scene() {   # name -> "seconds paced_from"
    case "$1" in
        exhibition) echo 260 12000 ;; doubles) echo 330 13300 ;; cup) echo 260 11400 ;; cupdoubles) echo 330 10800 ;;
        bowser) echo 203 10200 ;; ringshot) echo 226 10800 ;; piranha) echo 210 9600 ;;
    esac
}
shots() {   # the VS screen with the frame skip on (the noise of 2026-12-11): look at them
    case "$1" in
        doubles) seq -s, 13480 10 14100 ;; cupdoubles) seq -s, 11000 10 11500 ;;
    esac
}
inputs() {
    case "$1" in
        bowser) echo "$bowser" ;;
        *) cat "$mc/press-$1.txt" ;;
    esac
}
list=(${SCENES:-exhibition doubles cup cupdoubles bowser ringshot piranha})
i=0
for s in "${list[@]}"; do
    set -- $(scene "$s")
    run "$s" "$1" "$2" "$(inputs "$s")" "$(shots "$s")" &
    i=$((i + 1)); [ $((i % 4)) = 0 ] && wait
done
wait
SCENES="${list[*]}" python3 -I "$here/judge.py" "$out" "$here/standard.txt" "$mode"
