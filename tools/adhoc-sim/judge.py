"""tools/adhoc-sim/run.sh's verdict. judge.py OUT_DIR standard.txt [exhibition|doubles]
   The match windows (VI >= MATCH_VI, whole 300-VI windows) of each PSP in the "radio" run against
   the same PSP in the "ref" run (perfect network, same content): speed within 2% of the ref's and
   of the mode's standard (exhibition 5045 ms per 300 VIs, doubles 5670), frames shown at least
   95% of the ref's, frames moved at the game's speed at most 2 points fewer, waits for the other
   PSP at most 1% of the time, no DESYNC, no errors."""
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from session import rows

MATCH_VI = 6000

def avg(path):
    rs = [r for r in rows(path) if r[0] >= MATCH_VI]
    if not rs:
        return None
    n = len(rs)
    return {'n': n, 'real': sum(r[1] for r in rs) / n, 'shown': sum(r[2] for r in rs) / n,
            'moved': sum(r[3] for r in rs) / n, 'rtt': sum(r[4] for r in rs) / n, 'delay': sum(r[5] for r in rs) / n,
            'waits': sum(r[6] for r in rs) / n, 'net': sum(r[7] for r in rs) / n}

def problems(path):
    bad = []
    for l in open(path, errors='replace'):
        if 'DESYNC' in l or ' !E ' in l:
            bad.append(l.strip()[:160])
    return bad

def main():
    d, std = sys.argv[1], sys.argv[2]
    mode = sys.argv[3] if len(sys.argv) > 3 else 'exhibition'
    ex = None
    for l in open(std):
        if l.startswith(mode + ' '):
            f = l.split(); ex = (float(f[2]), float(f[3]), float(f[4]))
    print('standard (%s, one PSP): %.0f ms per 300 VIs, %.1f frames shown, %.1f%% moved' % (mode, ex[0], ex[1], 100 * ex[2]))
    fails = []
    for who, name in (('h', 'host'), ('j', 'joiner')):
        r = {}
        for run in ('ref', 'radio'):
            log = os.path.join(d, run, who, 'log.txt')
            ec = open(os.path.join(d, run, who, 'exit.txt')).read().strip()
            if ec != '0':
                fails.append('%s %s: exit %s' % (run, name, ec))
            r[run] = avg(log)
            fails += ['%s %s: %s' % (run, name, b) for b in problems(log)]
            a = r[run]
            if a:
                print('%-6s %-6s %2d windows: %5.0f ms per 300 VIs, %5.1f shown, %5.1f%% moved, waits %4.0f ms, round trip %3.0f ms, delay %.1f polls'
                      % (run, name, a['n'], a['real'], a['shown'], 100 * a['moved'], a['waits'], a['rtt'], a['delay']))
        a, b = r['ref'], r['radio']
        if not a or not b:
            fails.append('%s: no match windows' % name); continue
        if b['real'] > a['real'] * 1.02 or b['real'] > ex[0] * 1.02: fails.append('%s: speed %.0f ms per 300 VIs (ref %.0f)' % (name, b['real'], a['real']))
        if b['shown'] < a['shown'] * 0.95: fails.append('%s: %.1f frames shown (ref %.1f)' % (name, b['shown'], a['shown']))
        if b['moved'] < a['moved'] - 0.02: fails.append('%s: %.1f%% moved (ref %.1f%%)' % (name, 100 * b['moved'], 100 * a['moved']))
        if b['waits'] > 0.01 * b['real']: fails.append('%s: waits %.0f ms per window' % (name, b['waits']))
    for f in fails:
        print('  ' + f)
    print('AD HOC AT THE STANDARD' if not fails else 'AD HOC BELOW THE STANDARD')
    sys.exit(1 if fails else 0)

if __name__ == '__main__':
    main()
