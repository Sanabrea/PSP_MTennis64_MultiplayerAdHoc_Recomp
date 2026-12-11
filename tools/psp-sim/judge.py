"""Sums up tools/psp-sim/run.sh's scenes and checks them against the standard.
   judge.py OUT_DIR standard.txt check|--write"""
import os, re, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from windows import windows

SCENES = ['exhibition', 'bowser', 'ringshot', 'piranha']
PACED = {'exhibition': 12000, 'bowser': 10200, 'ringshot': 10800, 'piranha': 9600}

def motion(path):
    """per window: frames on screen, moved at the game's speed, delay after their game time (ms)"""
    out = {}
    for line in open(path, errors='replace'):
        m = re.search(r' (f\d+) T\d+\s+PERF GFX motion: of (\d+) frames on screen, (\d+) moved.*?on screen (\d+) ms after', line)
        if m:
            out[m.group(1)] = (int(m.group(2)), int(m.group(3)), int(m.group(4)))
    return out

def summary(d, scene):
    log = os.path.join(d, scene, 'log.txt')
    mo = motion(log)
    ws = [w for w in windows(log) if int(w['f'][1:]) >= PACED[scene] + 300 and w['f'] in mo and w.get('real') and w['vis'] == 300]
    if not ws:
        return None
    n = len(ws)
    on = sum(mo[w['f']][0] for w in ws); moved = sum(mo[w['f']][1] for w in ws)
    return {
        'windows': n,
        'real': sum(w['real'] for w in ws) / n,                 # ms per 300 VIs (5000 = the console's speed)
        'shown': sum(w['drawn'] for w in ws) / n,               # frames drawn and shown per 300 VIs
        'moved': moved / on if on else 0.0,                     # of those, moved at the game's speed
        'delay': sum(mo[w['f']][2] for w in ws) / n,            # ms from game time to screen
        'ms': sum(w['ms'] for w in ws) / n,                     # renderer ms per drawn task (simulated)
    }

def main():
    d, std_path, mode = sys.argv[1:4]
    res = {}
    bad = []
    for s in SCENES:
        ex = open(os.path.join(d, s, 'exit.txt')).read().strip()
        r = summary(d, s)
        if ex != '0' or not r:
            bad.append('%s: exit %s, %s' % (s, ex, 'no paced windows' if not r else 'ran'))
            continue
        w = sum(1 for l in open(os.path.join(d, s, 'log.txt'), errors='replace') if '!W' in l or '!E' in l)
        if w:
            bad.append('%s: %d warnings/errors' % (s, w))
        res[s] = r
    if mode == '--write':
        with open(std_path, 'w') as f:
            f.write('# scene windows real_ms_per_300VI frames_shown moved_ratio delay_ms renderer_ms (tools/psp-sim/run.sh --write)\n')
            for s, r in res.items():
                f.write('%s %d %.0f %.1f %.3f %.0f %.1f\n' % (s, r['windows'], r['real'], r['shown'], r['moved'], r['delay'], r['ms']))
        print('standard written:', std_path)
    std = {}
    for line in open(std_path):
        if line.startswith('#') or not line.strip():
            continue
        p = line.split()
        std[p[0]] = {'real': float(p[2]), 'shown': float(p[3]), 'moved': float(p[4]), 'delay': float(p[5]), 'ms': float(p[6])}
    for s in SCENES:
        if s not in res:
            continue
        r, t = res[s], std.get(s)
        line = '%-10s speed %5.0f ms/300 VIs  shown %5.1f  moved %4.1f%%  delay %4.0f ms  renderer %4.1f ms' % (
            s, r['real'], r['shown'], 100 * r['moved'], r['delay'], r['ms'])
        if t:
            line += '   (standard %5.0f, %5.1f, %4.1f%%, %4.0f, %4.1f)' % (t['real'], t['shown'], 100 * t['moved'], t['delay'], t['ms'])
            why = []
            if r['real'] > t['real'] * 1.03 + 30: why.append('slower game')
            if r['shown'] < t['shown'] * 0.94 - 1: why.append('fewer frames shown')
            if r['moved'] < t['moved'] - 0.03: why.append('less even motion')
            if r['delay'] > t['delay'] * 1.15 + 10: why.append('more delay')
            if why: bad.append('%s: %s' % (s, ', '.join(why)))
        print(line)
    if bad:
        for b in bad: print('  FAIL', b)
        print('PSP SIMULATION BELOW THE STANDARD')
        sys.exit(1)
    print('PSP SIMULATION AT THE STANDARD')

main()
