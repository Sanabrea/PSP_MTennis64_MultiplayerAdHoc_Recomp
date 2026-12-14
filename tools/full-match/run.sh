#!/bin/bash
# Every mode played from the start of the game to the end of its matches and the screens after
# them, on the Mac (2026-12-14: the PSP switched itself off in the cup's next match, a path no
# scene reached: mac-check's scenes stop inside the first match). Each scene: the menus as in
# tools/mac-check (its press-*.txt), then A every 45 VIs (the screens after a match, rematches).
# The matches play themselves: from the match setup on, player 1 is held as a computer player
# (80065238 = FF, the controller of player 1; the game writes 00 there for a human), as a
# GameShark would (the same RAM write at every controller read, so a run is reproducible). In the
# cups player 1 also always serves (80153445 = 0), so player 1's side wins and the cup goes on to
# its next match, the final (two sets), the trophy and a new cup. Piranha Challenge ends by itself.
# What the scene must reach (else it fails): matches ended (a set count back to 0) or, for
# Piranha, returns to the menus. marathon: the user's PSP session of 2026-12-14 in one run (five
# modes left 25 s in, then the whole cup doubles; see marathon.py).
#   tools/full-match/run.sh OUT_DIR [scene...]     default: all of them
# MT_BIN: the build to run (default build/host-asan/mt_host: make host-asan, the runtime with
# AddressSanitizer and UBSan: an access out of its buffers stops the run with where it happened).
# MT_GFX_NULL=1: no drawing (fast, for the flow only). MT_FRAMESKIP=force2: two of every three
# frames that may go left undrawn, as the PSP does in matches (its other paths). FULL_MATCH_SUMMARY_ONLY=1:
# only the checks, on the logs already in OUT_DIR. Fails on a crash, a sanitizer report,
# warnings or errors in the log, or a scene that did not reach its ends.
set -u
# bash reads a script as it runs: run a copy, so editing this file never breaks a run in progress
if [ -z "${FULL_MATCH_COPY:-}" ]; then
    copy="$(mktemp -t full-match)"; cp "$0" "$copy"
    FULL_MATCH_COPY="$(cd "$(dirname "$0")" && pwd)" exec bash "$copy" "$@"
fi
here="$FULL_MATCH_COPY"
port="$(cd "$here/../.." && pwd)"
out="${1:?usage: run.sh OUT_DIR [scene...]}"; shift
rom="${MT_ROM:-$port/../Mario Tennis (USA).z64}"
bin="${MT_BIN:-$port/build/host-asan/mt_host}"
mc="$port/tools/mac-check"
mkdir -p "$out"
W=8015344A,8015344B,8015344D,8015344E,8015344F,80153450
# scene: press file, VI of its match setup (the pokes from there), seconds, what it must reach
spec() {
    case "$1" in
        exhibition)  echo "exhibition 10124 900 matches 3 80065238=FF" ;;
        doubles)     echo "doubles 10124 900 matches 3 80065238=FF" ;;
        bowser)      echo "bowser 10124 900 matches 3 80065238=FF" ;;
        cup)         echo "cup 10732 1350 matches 4 80065238=FF,80153445=0" ;;
        cupdoubles)  echo "cupdoubles 10734 1350 matches 3 80065238=FF,80153445=0" ;;
        bowserdoubles) echo "bowserdoubles 10124 900 matches 3 80065238=FF" ;;
        piranha)     echo "piranha 0 700 menus 3 -" ;;
        ringshot)    echo "ringshot 0 800 menus 2 -" ;;
        marathon)    echo "marathon 38795 1750 matches 3 80065238=FF,80153445=0" ;;
    esac
}
scenes="${*:-exhibition doubles cup cupdoubles bowser bowserdoubles piranha ringshot marathon}"
run() {
    read -r file from secs _ _ pk <<<"$(spec "$1")"
    local press last pf="$mc/press-$file.txt"; [ -f "$pf" ] || pf="$here/press-$file.txt"; press="$(cat "$pf")"
    [ "$1" = bowser ] && for v in $(seq 11700 240 12000); do press="$press,$v:8000,$((v+6)):0,$((v+40)):8000,$((v+46)):0"; done
    last=$(echo "$press" | tr ',' '\n' | tail -1 | cut -d: -f1)
    # Ring Shot never ends by itself (until the player's side scores its target of rings): it is
    # left from the pause menu (Start, right four times to the menu icon, A), twice.
    local quits=""; [ "$1" = ringshot ] && quits="24000 40000"
    for v in $(seq $((last + 80)) 45 $((secs * 60))); do
        local skip=0
        for q in $quits; do [ "$v" -ge $((q - 60)) ] && [ "$v" -lt $((q + 400)) ] && skip=1; done
        [ $skip = 0 ] && press="$press,$v:8000,$((v+6)):0"
    done
    for q in $quits; do press="$press,$q:1000,$((q+6)):0,$((q+80)):0100,$((q+86)):0,$((q+120)):0100,$((q+126)):0,$((q+160)):0100,$((q+166)):0,$((q+200)):0100,$((q+206)):0,$((q+260)):8000,$((q+266)):0"; done
    press="$(echo "$press" | tr ',' '\n' | sort -t: -k1,1n | tr '\n' ',' | sed 's/,$//')"
    [ "$pk" = - ] && pk="" || pk="$from-9999999:$pk"
    mkdir -p "$out/$1"
    MT_DIR="$out/$1" MT_SECONDS="$secs" MT_PRESS="$press" MT_WATCH="$W" MT_POKE="$pk" \
    MT_SHOT_EVERY="${MT_SHOT_EVERY:-0}" MT_ROM="$rom" ASAN_OPTIONS=halt_on_error=1 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
        "$bin" >"$out/$1/stdout.txt" 2>&1
    echo $? >"$out/$1/exit.txt"
}
[ "${FULL_MATCH_SUMMARY_ONLY:-}" = 1 ] || {
n=0
for s in $scenes; do run "$s" & n=$((n + 1)); [ $((n % 4)) = 0 ] && wait; done
wait
}
fail=0
for s in $scenes; do
    log="$out/$s/log.txt"
    bad=()
    [ "$(cat "$out/$s/exit.txt")" = 0 ] || bad+=("exit code $(cat "$out/$s/exit.txt")")
    grep -q 'ERROR: AddressSanitizer\|runtime error:' "$out/$s/stdout.txt" && bad+=("sanitizer: $(grep -m1 'ERROR: AddressSanitizer\|runtime error:' "$out/$s/stdout.txt" | cut -c1-160)")
    w=$(grep -c "!W\|!E" "$log" 2>/dev/null); w=$((w - $(grep -c '32006 Hz' "$log" 2>/dev/null)))
    [ "$w" -le 0 ] || bad+=("$w warnings/errors")
    read -r _ _ _ what need _ <<<"$(spec "$s")"
    ends=$(grep -c 'RAM 8015344F: .. -> 00\|RAM 80153450: .. -> 00' "$log")
    menus=$(grep 'code segment rom 0x009CD770' "$log" | awk '$2 > "f003000"' | grep -c .)
    saves=$(grep -c 'SAVE saved' "$log")
    got=$ends; [ "$what" = menus ] && got=$menus
    [ "$got" -ge "$need" ] || bad+=("reached $got $what of $need")
    printf '%-11s matches ended %2s, back to the menus %2s, saves %2s, last VI %s  ' "$s" "$ends" "$menus" "$saves" "$(tail -1 "$log" | awk '{print $2}')"
    if [ ${#bad[@]} = 0 ]; then echo ok; else echo "FAIL: ${bad[*]}"; fail=1; fi
done
[ $fail = 0 ] && echo "FULL MATCHES PASSED" || echo "FULL MATCHES FAILED"
exit $fail
