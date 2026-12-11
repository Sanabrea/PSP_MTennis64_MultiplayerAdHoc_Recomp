"""Sums up tools/psp-sim/run.sh's scenes and checks them against the standard.
   judge.py OUT_DIR standard.txt check|--write"""
import os, re, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from windows import windows

SCENES = os.environ.get('SCENES', 'exhibition doubles cup cupdoubles bowser ringshot piranha').split()
PACED = {'exhibition': 12000, 'doubles': 13300, 'cup': 11400, 'cupdoubles': 10800, 'bowser': 10200, 'ringshot': 10800, 'piranha': 9600}
# The audio's margin: the Media Engine busy at most ME_SHARE of the time in any window (its time is
# an estimate until the PSP's own counts refit it), and the game never waiting for it.
ME_SHARE = 0.60
FRAME_US = 1e6 / 60

def audio(path, first):
    """per window after `first`: (VI, ME us per task, max, main CPU us per task, waits, ms waited)"""
    out = []
    for line in open(path, errors='replace'):
        m = re.search(r' f0*(\d+) T\d+\s+PERF audio: (\d+) tasks on the \S+(?: \S+)?, (\d+) us each \(max (\d+)\).*?main CPU (\d+) us each, waited for it (\d+) times \(([\d.]+) ms\)', line)
        if m and int(m.group(1)) >= first and int(m.group(2)) >= 200:
            out.append((int(m.group(1)), int(m.group(3)), int(m.group(4)), int(m.group(5)), int(m.group(6)), float(m.group(7))))
    return out

def motion(path):
    """per window: frames on screen, moved at the game's speed, delay after their game time (ms)"""
    out = {}
    for line in open(path, errors='replace'):
        m = re.search(r' (f\d+) T\d+\s+PERF GFX motion: of (\d+) frames on screen, (\d+) moved.*?on screen (\d+) ms after', line)
        if m:
            out[m.group(1)] = (int(m.group(2)), int(m.group(3)), int(m.group(4)))
    return out

def sound(path):
    """per window: times the speaker ran dry (the game's sound came too late), longest gap (ms)"""
    out = {}
    for line in open(path, errors='replace'):
        m = re.search(r' (f\d+) T\d+\s+PERF sound out: .*?came at most (\d+) ms apart\).*? (\d+) times ran dry', line)
        if m:
            out[m.group(1)] = (int(m.group(3)), int(m.group(2)))
    return out

def summary(d, scene):
    log = os.path.join(d, scene, 'log.txt')
    mo = motion(log)
    so = sound(log)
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
        'dry': sum(so.get(w['f'], (0, 0))[0] for w in ws) / n,  # times the speaker ran dry per 300 VIs
        'gap': max(so.get(w['f'], (0, 0))[1] for w in ws),      # the game's sound at most this far apart (ms)
        'idle': sum(w.get('slept', 0) for w in ws) / sum(w['real'] for w in ws),   # share of the time asleep: the margin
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
            f.write('# scene windows real_ms_per_300VI frames_shown moved_ratio delay_ms renderer_ms speaker_dry_per_300VI (tools/psp-sim/run.sh --write)\n')
            for s, r in res.items():
                f.write('%s %d %.0f %.1f %.3f %.0f %.1f %.2f\n' % (s, r['windows'], r['real'], r['shown'], r['moved'], r['delay'], r['ms'], r['dry']))
        print('standard written:', std_path)
    std = {}
    for line in open(std_path):
        if line.startswith('#') or not line.strip():
            continue
        p = line.split()
        std[p[0]] = {'real': float(p[2]), 'shown': float(p[3]), 'moved': float(p[4]), 'delay': float(p[5]), 'ms': float(p[6]),
                     'dry': float(p[7]) if len(p) > 7 else None}
    for s in SCENES:
        if s not in res:
            continue
        r, t = res[s], std.get(s)
        line = '%-10s speed %5.0f ms/300 VIs  shown %5.1f (%4.1f a second)  moved %4.1f%%  delay %4.0f ms  renderer %4.1f ms  sound dry %.1f (gap %d ms)  asleep %2.0f%%' % (
            s, r['real'], r['shown'], 1000 * r['shown'] / r['real'], 100 * r['moved'], r['delay'], r['ms'], r['dry'], r['gap'], 100 * r['idle'])
        if t:
            line += '   (standard %5.0f, %5.1f (%4.1f), %4.1f%%, %4.0f, %4.1f)' % (t['real'], t['shown'], 1000 * t['shown'] / t['real'], 100 * t['moved'], t['delay'], t['ms'])
            why = []
            if r['real'] > t['real'] * 1.03 + 30: why.append('slower game')
            # frames a real second (what the eye sees): per 300 VIs a faster game would count as fewer
            if r['shown'] / r['real'] < t['shown'] / t['real'] * 0.94 - 0.0002: why.append('fewer frames a second')
            if r['moved'] < t['moved'] - 0.03: why.append('less even motion')
            if r['delay'] > t['delay'] * 1.15 + 10: why.append('more delay')
            if t['dry'] is not None and r['dry'] > t['dry'] * 1.25 + 0.3: why.append('sound ran dry more often')
            if why: bad.append('%s: %s' % (s, ', '.join(why)))
        print(line)
        au = audio(os.path.join(d, s, 'log.txt'), PACED[s] + 300)
        if au:
            worst = max(au, key=lambda x: x[1])
            waited = sum(x[5] for x in au)
            print('           audio: Media Engine %4.1f ms a task on average, %4.1f in the heaviest window (VI %d; %2.0f%% busy), longest task %4.1f; main CPU %3.0f us a task; game waited %d times, %.0f ms' % (
                sum(x[1] for x in au) / len(au) / 1000, worst[1] / 1000, worst[0], 100 * worst[1] / FRAME_US, max(x[2] for x in au) / 1000,
                sum(x[3] for x in au) / len(au), sum(x[4] for x in au), waited))
            if worst[1] > ME_SHARE * FRAME_US: bad.append('%s: audio keeps the Media Engine %.0f%% busy (over %.0f%%)' % (s, 100 * worst[1] / FRAME_US, 100 * ME_SHARE))
            if waited > 20 * len(au): bad.append('%s: the game waited %.0f ms for the audio' % (s, waited))
    if bad:
        for b in bad: print('  FAIL', b)
        print('PSP SIMULATION BELOW THE STANDARD')
        sys.exit(1)
    print('PSP SIMULATION AT THE STANDARD')

main()
