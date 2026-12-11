"""Fits the PSP renderer's cost per drawn task (us) to its work counts, from PSP logs.
   python3 -I tools/psp-sim/fit.py [--header src/psp_cost.h] LOG...
   prints the fit and its error per window; --header writes the coefficients for the Mac's
   simulation (MT_GFX_SLOW=psp). The time a frame waited for the one before to go on screen is
   not the renderer's: left out. Windows of fewer than 20 drawn tasks are left out."""
import sys, os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from windows import windows

FEATS = ['cmds', 'verts', 'tris', 'rects', 'batches', 'tmem_rec', 'tmem_now', 'dec_kb', 'gi_tris', 'mix', 'scr', 'dfill']

def solve(A, b):
    n = len(b)
    M = [row[:] + [b[i]] for i, row in enumerate(A)]
    for c in range(n):
        p = max(range(c, n), key=lambda r: abs(M[r][c]))
        M[c], M[p] = M[p], M[c]
        if abs(M[c][c]) < 1e-12:
            return None
        for r in range(n):
            if r != c:
                f = M[r][c] / M[c][c]
                for k in range(c, n + 1):
                    M[r][k] -= f * M[c][k]
    return [M[i][n] / M[i][i] for i in range(n)]

def lsq(X, y, cols):
    """least squares on the given columns (plus intercept), non-negative by dropping negatives"""
    cols = list(cols)
    while True:
        rows = [[1.0] + [x[c] for c in cols] for x in X]
        k = len(cols) + 1
        A = [[sum(r[i] * r[j] for r in rows) for j in range(k)] for i in range(k)]
        b = [sum(r[i] * yy for r, yy in zip(rows, y)) for i in range(k)]
        w = solve(A, b)
        neg = [c for c, v in zip(cols, w[1:]) if v < 0]
        if not neg:
            return dict(zip(['const'] + cols, w))
        cols.remove(min(neg, key=lambda c: w[1 + cols.index(c)]))

def build_of(path):
    for line in open(path, errors='replace'):
        if 'build ' in line:
            return line.split('build ')[1].split()[0]
    return '?'

def per_task(w):
    t = w['tasks']
    return {f: w.get(f, 0) / t for f in FEATS}

if __name__ == '__main__':
    args, header = sys.argv[1:], None
    if args and args[0] == '--header':
        header, args = args[1], args[2:]
    X, y, tags = [], [], []
    for path in args:
        for w in windows(path):
            if w['tasks'] < 20:
                continue
            X.append(per_task(w)); y.append(w['ms'] * 1000 - w.get('hold', 0) * 1000 / w['tasks']); tags.append((os.path.basename(path)[:8], w['f'], w['ms'] - w.get('hold', 0) / w['tasks']))
    m = lsq(X, y, FEATS)
    pred = [m['const'] + sum(m.get(f, 0) * x[f] for f in FEATS) for x in X]
    err = [p - yy for p, yy in zip(pred, y)]
    rms = (sum(e * e for e in err) / len(err)) ** 0.5
    print('windows', len(y), 'rms error %.1f ms' % (rms / 1000), 'max %.1f ms' % (max(abs(e) for e in err) / 1000))
    for k, v in m.items():
        print('  %-9s %10.4f us' % (k, v))
    for t, p, e in zip(tags, pred, err):
        print('  %s %s measured %5.1f predicted %5.1f' % (t[0], t[1], t[2], p / 1000))
    if header:
        builds = sorted(set(build_of(p) for p in args))
        with open(header, 'w') as h:
            h.write('/* The PSP renderer\'s time per drawn task (us) from that task\'s work, for the Mac\'s simulation\n'
                    ' * of the PSP (MT_GFX_SLOW=psp). Written by tools/psp-sim/fit.py from %d windows of PSP logs\n'
                    ' * (builds %s): error %.1f ms rms, %.1f at most, per 300-VI window. */\n'
                    % (len(y), ', '.join(builds), rms / 1000, max(abs(e) for e in err) / 1000))
            h.write('#define PSP_COST_CONST %.1ff\n' % m['const'])
            for f in FEATS:
                h.write('#define PSP_COST_%s %.4ff\n' % (f.upper(), m.get(f, 0.0)))
