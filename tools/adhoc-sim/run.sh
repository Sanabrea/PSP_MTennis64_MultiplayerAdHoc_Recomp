#!/bin/bash
# Ad hoc fluidity gate (no ad hoc EBOOT without it): two Mac instances, paced like the PSP
# (MT_GFX_SLOW=psp, MT_FRAMESKIP=auto, real time from VI 3000), host and joiner through the window
# into a 2P match. Run twice: "ref" with a perfect network (the same content's own fluidity) and
# "radio" with the PSP's radio as measured (one way 15-40 ms, 3% loss, 250 us of the network
# threads' CPU a packet). judge.py compares the match windows: the radio run must keep the ref's
# speed and frames, with almost no waits. Usage: tools/adhoc-sim/run.sh OUT_DIR [radio env...]
#   MT_BIN=path  another build of mt_host;  MODE=doubles  the host picks doubles (2 humans + 2 CPUs)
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
PJ="900:1000,906:0,1300:1000,1306:0,1700:8000,1706:0,2000:1000,2006:0,2400:8000,2406:0,2800:0100,2806:0,3100:0100,3106:0,3250:0200,3256:0,3400:0100,3406:0,3420:0200,3426:0,3500:8000,3506:0,3600:0400,3606:0,3700:8000,3706:0,4400:0400,4406:0,4550:8000,4556:0,4950:8000,4956:0,5350:8000,5356:0,5750:8000,5756:0,6150:8000,6156:0,6550:8000,6556:0,6950:8000,6956:0,7350:8000,7356:0,7750:8000,7756:0,8150:8000,8156:0,8550:8000,8556:0"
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
python3 -I "$here/judge.py" "$out" "$port/tools/psp-sim/standard.txt" "${MODE:-exhibition}"
