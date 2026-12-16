#!/bin/bash
# Ad hoc fluidity gate (no ad hoc EBOOT without it): two Mac instances, paced like the PSP
# (MT_GFX_SLOW=psp, MT_FRAMESKIP=auto, real time from VI 3000), host and joiner through the window
# into a 2P match. Run twice: "ref" with a perfect network (the same content's own fluidity) and
# "radio" with the PSP's radio as measured (one way 15-40 ms, 3% loss, 250 us of the network
# threads' CPU a packet). judge.py compares the match windows: the radio run must keep the ref's
# speed and frames, with almost no waits. Usage: tools/adhoc-sim/run.sh OUT_DIR [radio env...]
#   MT_BIN=path  another build of mt_host;  MODE=doubles  the host picks doubles (2 humans + 2 CPUs)
#   MODE=ringshot|ringshotd|bowser|bowserd  2P Ring Shot / Bowser Stage, singles or doubles (Play Mode:
#                right once / twice, then Singles or Doubles), both players pressing A and moving the
#                stick every 45 VIs once there (like a match being played); judged against the one-PSP
#                standard of Ring Shot / Bowser Stage (singles, with that scene's characters) or doubles
#                (four players). MT_SHOTS=vi,... on both PSPs to check what was played
#   REF=dir      reuse an earlier run's ref (same build, same MODE)
set -e
here="$(cd "$(dirname "$0")" && pwd)"
port="$here/../.."
out="$1"; shift || true
radio=("$@")
[ ${#radio[@]} -eq 0 ] && radio=(MT_NET_DELAY=15 MT_NET_JITTER=25 MT_NET_LOSS=3 MT_NET_CPU_US=250)
rom="${MT_ROM:-$port/../Mario Tennis (USA).z64}"
bin="${MT_BIN:-$port/build/host/mt_host}"
PH="900:1000,906:0,1300:1000,1306:0,1700:8000,1706:0,2000:1000,2006:0,2400:8000,2406:0,2800:0100,2806:0,3000:8000,3006:0,3200:8000,3206:0,4300:8000,4306:0,4700:8000,4706:0,5100:8000,5106:0,5500:8000,5506:0,5900:8000,5906:0,6300:8000,6306:0,6700:8000,6706:0,7100:8000,7106:0,7500:8000,7506:0,7900:8000,7906:0,8300:8000,8306:0"
[ "${MODE:-exhibition}" = doubles ] && PH="${PH/4700:8000/4660:0100,4666:0,4700:8000}"
std="${MODE:-exhibition}"
PJ="900:1000,906:0,1300:1000,1306:0,1700:8000,1706:0,2000:1000,2006:0,2400:8000,2406:0,2800:0100,2806:0,3100:0100,3106:0,3250:0200,3256:0,3400:0100,3406:0,3420:0200,3426:0,3500:8000,3506:0,3600:0400,3606:0,3700:8000,3706:0,4400:0400,4406:0,4550:8000,4556:0,4950:8000,4956:0,5350:8000,5356:0,5750:8000,5756:0,6150:8000,6156:0,6550:8000,6556:0,6950:8000,6956:0,7350:8000,7356:0,7750:8000,7756:0,8150:8000,8156:0,8550:8000,8556:0"
spam() {   # first VI, seed: A every 45 VIs with the stick swinging, to the end of the run
    python3 -I - "$1" "$2" <<'PY'
import sys, random
v0, seed = int(sys.argv[1]), int(sys.argv[2]); r = random.Random(seed); out = []
for v in range(v0, 150 * 60, 45):
    x = r.choice([-70, -40, 0, 40, 70]); y = r.choice([-60, 0, 60])
    out += ['%d:8000/%d/%d' % (v, x, y), '%d:0/%d/%d' % (v + 6, x, y)]
print(','.join(out))
PY
}
case "${MODE:-exhibition}" in
    ringshot|ringshotd|bowser|bowserd)
        # Every menu chosen by its own press, spaced for the screens as paced (checked with shots on
        # 2026-12-16: until then the host's presses for Play Mode came while the joiner was still on
        # Player Select, and all four played Exhibition singles). Player Select: the host goes down
        # from Mario to Wario and picks at 4300; the joiner, on Luigi, goes down to Waluigi at 4400,
        # then to Toad (Ring Shot) or up and left to Mario (Bowser Stage) and picks at 4520: the
        # characters of the one-PSP scene it is judged against. Then the host alone: Play Mode, Singles
        # or Doubles, 50 rings or 1 set, the court; both swinging from 5300.
        PH="$(echo "$PH" | tr ',' '\n' | awk -F: '$1 <= 4306' | paste -sd, -),4200:0400,4206:0"
        PJ="$(echo "$PJ" | tr ',' '\n' | awk -F: '$1 <= 4406' | paste -sd, -)"   # not the joiner's A at 4550 (Exhibition)
        case "$MODE" in
            ringshot*) PJ="$PJ,4440:0100,4446:0,4470:0100,4476:0"; PH="$PH,4680:0100,4686:0,4740:8000,4746:0"; std=ringshot ;;
            bowser*)   PJ="$PJ,4440:0800,4446:0,4470:0200,4476:0"; PH="$PH,4680:0100,4686:0,4720:0100,4726:0,4780:8000,4786:0"; std=bowser ;;
        esac
        PJ="$PJ,4520:8000,4526:0"
        case "$MODE" in
            ringshot)  PH="$PH,4820:8000,4826:0,4900:8000,4906:0,4980:8000,4986:0,5060:8000,5066:0" ;;
            ringshotd) PH="$PH,4800:0100,4806:0,4840:8000,4846:0,4920:8000,4926:0,5000:8000,5006:0,5080:8000,5086:0"; std=doubles ;;
            bowser)    PH="$PH,4860:8000,4866:0,4940:8000,4946:0,5020:8000,5026:0" ;;
            bowserd)   PH="$PH,4840:0100,4846:0,4870:8000,4876:0,4950:8000,4956:0,5030:8000,5036:0"; std=doubles ;;
        esac
        PH="$PH,$(spam 5300 1)"; PJ="$PJ,$(spam 5320 2)"
        PH="$(echo "$PH" | tr ',' '\n' | sort -t: -k1,1n -s | paste -sd, -)"; PJ="$(echo "$PJ" | tr ',' '\n' | sort -t: -k1,1n -s | paste -sd, -)" ;;
esac
pair() {   # name port env...
    local name=$1 p=$2; shift 2
    mkdir -p "$out/$name/h" "$out/$name/j"
    common=(MT_NET_PORT=$p MT_SECONDS=150 MT_PACED=3000 MT_FRAMESKIP=auto MT_GFX_SLOW=psp MT_ROM="$rom" "$@")
    env "${common[@]}" MT_NET=0 MT_DIR="$out/$name/h" MT_PRESS="$PH" "$bin" >"$out/$name/h/stdout.txt" 2>&1 &
    local hp=$!
    env "${common[@]}" MT_NET=1 MT_DIR="$out/$name/j" MT_PRESS="$PJ" "$bin" >"$out/$name/j/stdout.txt" 2>&1 &
    local jp=$!
    local rc=0; wait $hp || rc=$?; echo $rc > "$out/$name/h/exit.txt"
    rc=0; wait $jp || rc=$?; echo $rc > "$out/$name/j/exit.txt"
}
p0=${PORT:-47300}   # PORT=n: another pair of ports, for two gates at once
if [ -n "$REF" ]; then mkdir -p "$out"; ln -sfn "$REF" "$out/ref"; else pair ref $p0; fi   # REF=dir: an earlier run's ref
pair radio $((p0 + 50)) "${radio[@]}"
python3 -I "$here/judge.py" "$out" "$port/tools/psp-sim/standard.txt" "$std"
