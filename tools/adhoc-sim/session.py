"""Per-window fluidity of an ad hoc session's log.txt (Mac pair or PSP), next to psp-sim's standard.
   session.py LOG [LOG...]: one line per 300-VI window: real ms, frames shown, moved %, the waits for
   the other PSP and the network's own time. Same counts as tools/psp-sim/judge.py."""
import os, re, sys
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'psp-sim'))
from windows import windows

def motion(path):
    """per window: frames on screen, moved at the game's speed, delay (as tools/psp-sim/judge.py)"""
    out = {}
    for line in open(path, errors='replace'):
        m = re.search(r' (f\d+) T\d+\s+PERF GFX motion: of (\d+) frames on screen, (\d+) moved.*?on screen (\d+) ms after', line)
        if m:
            out[m.group(1)] = (int(m.group(2)), int(m.group(3)), int(m.group(4)))
    return out

def net(path):
    out = {}
    for line in open(path, errors='replace'):
        m = re.search(r' f0*(\d+) T\d+\s+NET\s+VI \d+: round trip (\d+) ms.*?input delay (\d) polls.*?waits (\d+) \((\d+) ms', line)
        if m:
            y = re.search(r"network stack's time ([\d.]+) ms", line) or re.search(r"network threads' CPU (\d+) ms", line)
            out[int(m.group(1))] = (int(m.group(2)), int(m.group(3)), int(m.group(5)), float(y.group(1)) if y else 0.0)
    return out

def rows(path):
    mo, nt = motion(path), net(path)
    for w in windows(path):
        if w.get('vis') != 300 or 'real' not in w or w['f'] not in mo:
            continue
        v = int(w['f'][1:])
        near = [k for k in nt if abs(k - v) <= 15]   # the NET line comes at the session's own 300-VI marks
        n = nt[min(near, key=lambda k: abs(k - v))] if near else (0, 0, 0, 0.0)
        on, moved, _ = mo[w['f']]
        yield v, w['real'], w['drawn'], moved / on if on else 0.0, n[0], n[1], n[2], n[3], w.get('slept', 0.0)

if __name__ == '__main__':
    for p in sys.argv[1:]:
        print('==', p)
        print('   VI    real ms  shown  moved   rtt  delay  waits ms  net ms  slept ms')
        for r in rows(p):
            print('%6d  %8.0f  %5d  %5.1f%%  %4d  %5d  %8d  %6.1f  %8.1f' % (r[0], r[1], r[2], 100 * r[3], r[4], r[5], r[6], r[7], r[8]))
