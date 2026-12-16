#!/bin/bash
# Gate before any PSP build: plays nine scenes, then a HOME-exit run, on the Mac build (build/host/mt_host) and fails on
# anything the PSP would show as a fault.
#   tools/mac-check/run.sh OUT_DIR [--write-shots]
# Scenes: attract (demo), exhibition (scripted match), doubles (exhibition doubles), cup and
# cupdoubles (Mushroom Cup, singles and doubles), bowser (Bowser Stage with power shots), piranha
# (Piranha Challenge), ringshot (Ring Shot), quit (pause, End Game, a new match). Each writes
# OUT_DIR/<scene>/log.txt and screenshots: every 10 VIs of every VS screen (singles, doubles, cup,
# cup doubles, both of quit's; the noise of 2026-12-11 was there) and Ring Shot's start. Checks:
#   - every screenshot is the same picture, pixel for pixel, as the approved build's
#     (tools/mac-check/baseline/<scene>-shots.txt, a5b0b63's): a change that draws anything
#     differently fails until the pictures were looked at and written again with --write-shots;
#   - the game's sound (OUT_DIR/<scene>/sound.wav, what reaches the speaker, in order) is byte for
#     byte a5b0b63's (baseline/<scene>-sound.txt; --write-shots writes it too, after listening);
#   - the game's RAM (hash32 every 300 VIs) equals tools/mac-check/baseline/<scene>.txt: drawing
#     never changes the game (ad hoc lockstep);
#   - no warnings or errors in the log, no image left without memory, no effect "not drawn yet",
#     no bad display-list commands;
#   - per 300-VI window: pixels copied from the screen, textures evicted, rectangles not emulated
#     (printed; over the limits below = failure). Triangles the game draws into images the CPU
#     holds (none: the players' shadows are drawn by the GE): printed, not a failure.
#   - a run that ends as the PSP's HOME exit (audio jobs left, last report between two windows)
#     ends within 60 s with no errors ("exit": 2d00cb9 hung there on the PSP).
# Then tools/psp-sim/run.sh, which holds the speed and smoothness the user approved on the PSP.
set -u
here="$(cd "$(dirname "$0")" && pwd)"
port="$(cd "$here/../.." && pwd)"
out="${1:?usage: run.sh OUT_DIR [--write-shots]}"
write_shots="${2:-}"
rom="${MT_ROM:-$port/../Mario Tennis (USA).z64}"
bin="${MT_BIN:-$port/build/host/mt_host}"
MAX_RB=12000000      # pixels copied from the screen per window
MAX_EVICT=4000       # textures evicted per window
MAX_SKIP=2000        # rectangles not emulated per window
MAX_SLOW=200000      # TMEM words loaded the slow way (word by word, over images the CPU holds) per window
mkdir -p "$out"

bowser="$(cat "$here/press-bowser.txt")"
for v in $(seq 11700 240 12000); do bowser="$bowser,$v:8000,$((v+6)):0,$((v+40)):8000,$((v+46)):0"; done

run() {   # scene seconds shot_every press [shots]
    mkdir -p "$out/$1"
    MT_DIR="$out/$1" MT_WAV="$out/$1/sound.wav" MT_SHOT_EVERY="$3" MT_SHOTS="${5:-}" MT_SECONDS="$2" MT_PRESS="$4" MT_ROM="$rom" "$bin" >"$out/$1/stdout.txt" 2>&1
    echo $? >"$out/$1/exit.txt"
}
run attract 210 150 "" &
run exhibition 330 150 "$(cat "$here/press-exhibition.txt")" "$(seq -s, 12300 10 12600)" &
run bowser 203 20 "$bowser" &
run piranha 170 600 "$(cat "$here/press-piranha.txt")" &
run ringshot 226 500 "$(cat "$here/press-ringshot.txt")" "$(seq -s, 10200 20 10800)" &
# exhibition, pause, End Game, the menus and a new match (the menus' pictures land on the pause's snapshot)
run quit 340 300 "$(cat "$here/press-quit.txt")" "$(seq -s, 12300 10 12600),$(seq -s, 19500 10 19800)" &
wait
run doubles 330 600 "$(cat "$here/press-doubles.txt")" "$(seq -s, 13480 10 14100)" &
run cup 260 600 "$(cat "$here/press-cup.txt")" "$(seq -s, 11100 10 11400)" &
run cupdoubles 330 600 "$(cat "$here/press-cupdoubles.txt")" "$(seq -s, 11000 10 11500)" &
wait

fail=0
for s in attract exhibition doubles cup cupdoubles bowser piranha ringshot quit; do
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
    shots="$(cd "$out/$s" && md5 -r shot-*.png 2>/dev/null | awk '{print $2, $1}')"
    if [ "$write_shots" = --write-shots ]; then echo "$shots" >"$here/baseline/$s-shots.txt"
    elif [ "$shots" != "$(cat "$here/baseline/$s-shots.txt" 2>/dev/null)" ]; then
        nd=$(diff <(echo "$shots") "$here/baseline/$s-shots.txt" | grep -c '^<')
        bad+=("$nd pictures differ from the approved ones: $(diff <(echo "$shots") "$here/baseline/$s-shots.txt" | grep '^<' | head -4 | awk '{print $2}' | tr '\n' ' ')")
    fi
    snd="$(md5 -q "$out/$s/sound.wav" 2>/dev/null)"
    if [ "$write_shots" = --write-shots ]; then echo "$snd" >"$here/baseline/$s-sound.txt"
    elif [ "$snd" != "$(cat "$here/baseline/$s-sound.txt" 2>/dev/null)" ]; then bad+=("the sound differs from the approved build's"); fi
    sl=$(grep -o "[0-9]* TMEM words read back" "$log" | awk '{if ($1>m) m=$1} END {print m+0}')
    [ "$sl" -le $MAX_SLOW ] || bad+=("slow loads peak $sl words/window")
    printf '%-11s copies %9s px  evictions %5s  rects not emulated %5s  shadow tris %6s  hashes %3s  pictures %3s  sound %s  ' "$s" "$rb" "$ev" "$sk" "$tr" "$(echo "$got" | grep -c .)" "$(echo "$shots" | grep -c .)" "$(cmp -s <(echo "$snd") "$here/baseline/$s-sound.txt" && echo same || echo DIFF)"
    if [ ${#bad[@]} = 0 ]; then echo "ok"; else echo "FAIL: ${bad[*]}"; fail=1; fi
    grep -h "!W\|!E\|no memory\|wrote its RAM there\|left to the game's RAM" "$log" | grep -v "draws 3D into it" | sed -E 's/^ +[0-9.]+ //' | cut -c1-150 | sort | uniq -c | head -5 | sed 's/^/      /'
done
# The PSP's HOME exit (2d00cb9 left both PSPs on "Please wait..."): the Media Engine leaves its jobs
# and the last report (RAM hash) comes between two windows, audio tasks still in flight: the run must
# end, with no errors, within 60 s (MT_EXIT_HOME, src/sched.c).
mkdir -p "$out/exit"
MT_DIR="$out/exit" MT_SECONDS=41 MT_EXIT_HOME=1 MT_ROM="$rom" "$bin" >"$out/exit/stdout.txt" 2>&1 &
ep=$!
for i in $(seq 1 120); do kill -0 $ep 2>/dev/null || break; sleep 0.5; done
if kill -0 $ep 2>/dev/null; then
    kill -9 $ep; wait $ep 2>/dev/null
    echo "exit        FAIL: the HOME exit hung (last line: $(tail -1 "$out/exit/log.txt" | sed -E 's/^ +[0-9.]+ //' | cut -c1-90))"; fail=1
else
    wait $ep; rc=$?
    e=$(grep -c "!W\|!E" "$out/exit/log.txt")
    if [ $rc = 0 ] && [ "$e" = 0 ] && grep -q "HOME exit" "$out/exit/log.txt"; then echo "exit        as the PSP's HOME exit, audio in flight: ended  ok"
    else echo "exit        FAIL: exit code $rc, $e warnings/errors"; fail=1; fi
fi
[ $fail = 0 ] && echo "MAC CHECK PASSED" || echo "MAC CHECK FAILED"
exit $fail
