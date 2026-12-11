#!/bin/bash
# Gate before any PSP build: plays five scenes on the Mac build (build/host/mt_host) and fails on
# anything the PSP would show as a fault.
#   tools/mac-check/run.sh OUT_DIR
# Scenes: attract (demo), exhibition (scripted match), bowser (Bowser Stage with power shots),
# piranha (Piranha Challenge), ringshot (Ring Shot). Each writes OUT_DIR/<scene>/log.txt and
# screenshots. Checks:
#   - the game's RAM (hash32 every 300 VIs) equals tools/mac-check/baseline/<scene>.txt: drawing
#     never changes the game (ad hoc lockstep);
#   - no warnings or errors in the log, no image left without memory, no effect "not drawn yet",
#     no bad display-list commands;
#   - per 300-VI window: pixels copied from the screen, textures evicted, rectangles not emulated
#     (printed; over the limits below = failure). Triangles the game draws into images the CPU
#     holds (none: the players' shadows are drawn by the GE): printed, not a failure.
# Then tools/psp-sim/run.sh, which holds the speed and smoothness the user approved on the PSP.
set -u
here="$(cd "$(dirname "$0")" && pwd)"
port="$(cd "$here/../.." && pwd)"
out="${1:?usage: run.sh OUT_DIR}"
rom="${MT_ROM:-$port/../Mario Tennis (USA).z64}"
bin="$port/build/host/mt_host"
MAX_RB=12000000      # pixels copied from the screen per window
MAX_EVICT=4000       # textures evicted per window
MAX_SKIP=2000        # rectangles not emulated per window
MAX_SLOW=200000      # TMEM words loaded the slow way (word by word, over images the CPU holds) per window
mkdir -p "$out"

bowser="$(cat "$here/press-bowser.txt")"
for v in $(seq 11700 240 12000); do bowser="$bowser,$v:8000,$((v+6)):0,$((v+40)):8000,$((v+46)):0"; done

run() {   # scene seconds shot_every press
    mkdir -p "$out/$1"
    MT_DIR="$out/$1" MT_SHOT_EVERY="$3" MT_SECONDS="$2" MT_PRESS="$4" MT_ROM="$rom" "$bin" >"$out/$1/stdout.txt" 2>&1
    echo $? >"$out/$1/exit.txt"
}
run attract 210 150 "" &
run exhibition 330 150 "$(cat "$here/press-exhibition.txt")" &
run bowser 203 20 "$bowser" &
run piranha 170 600 "$(cat "$here/press-piranha.txt")" &
run ringshot 226 500 "$(cat "$here/press-ringshot.txt")" &
# exhibition, pause, End Game, the menus and a new match (the menus' pictures land on the pause's snapshot)
run quit 340 300 "$(cat "$here/press-quit.txt")" &
wait

fail=0
for s in attract exhibition bowser piranha ringshot quit; do
    log="$out/$s/log.txt"
    bad=()
    [ "$(cat "$out/$s/exit.txt")" = 0 ] || bad+=("exit code $(cat "$out/$s/exit.txt")")
    got="$(grep -o "hash32 at VI [0-9]*: [0-9A-F]*" "$log" | sed -E 's/hash32 at VI //')"
    [ "$got" = "$(cat "$here/baseline/$s.txt")" ] || bad+=("game RAM differs from the baseline")
    w=$(grep -c "!W\|!E" "$log"); [ "$w" = 0 ] || bad+=("$w warnings/errors")
    n=$(grep -c "no memory" "$log"); [ "$n" = 0 ] || bad+=("$n 'no memory'")
    n=$(grep -c "wrote its RAM there" "$log"); [ "$n" = 0 ] || bad+=("$n images overwritten by the game")
    n=$(grep -o "[0-9]* not drawn yet" "$log" | awk '{s+=$1} END {print s+0}'); [ "$n" = 0 ] || bad+=("$n effects not drawn")
    n=$(grep -o "bad commands [0-9]*" "$log" | awk '{if ($3>m) m=$3} END {print m+0}'); [ "$n" = 0 ] || bad+=("bad display-list commands")
    n=$(grep -o "[0-9]* screen triangles that used one" "$log" | awk '{s+=$1} END {print s+0}'); [ "$n" = 0 ] || bad+=("$n screen triangles lost (vertices loaded while drawing an image)")
    rb=$(grep -o "copied from the screen: [0-9]*" "$log" | awk '{if ($5>m) m=$5} END {print m+0}')
    sk=$(grep -o "; [0-9]* rectangles not emulated" "$log" | awk '{if ($2>m) m=$2} END {print m+0}')
    tr=$(grep -o "(shadows): [0-9]* triangles" "$log" | awk '{if ($2>m) m=$2} END {print m+0}')
    ev=$(grep -o "[0-9]* evicted so far" "$log" | awk '{if (NR>1 && $1-p>m) m=$1-p; p=$1} END {print m+0}')
    [ "$rb" -le $MAX_RB ] || bad+=("screen copies peak $rb px/window")
    [ "$ev" -le $MAX_EVICT ] || bad+=("texture evictions peak $ev/window")
    [ "$sk" -le $MAX_SKIP ] || bad+=("draws not emulated peak $sk/window")
    sl=$(grep -o "[0-9]* TMEM words read back" "$log" | awk '{if ($1>m) m=$1} END {print m+0}')
    [ "$sl" -le $MAX_SLOW ] || bad+=("slow loads peak $sl words/window")
    printf '%-11s copies %9s px  evictions %5s  rects not emulated %5s  shadow tris %6s  hashes %3s  ' "$s" "$rb" "$ev" "$sk" "$tr" "$(echo "$got" | grep -c .)"
    if [ ${#bad[@]} = 0 ]; then echo "ok"; else echo "FAIL: ${bad[*]}"; fail=1; fi
    grep -h "!W\|!E\|no memory\|wrote its RAM there\|left to the game's RAM" "$log" | grep -v "draws 3D into it" | sed -E 's/^ +[0-9.]+ //' | cut -c1-150 | sort | uniq -c | head -5 | sed 's/^/      /'
done
[ $fail = 0 ] && echo "MAC CHECK PASSED" || echo "MAC CHECK FAILED"
exit $fail
