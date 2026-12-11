"""Per-window renderer counts from a log.txt (PSP or Mac): one dict per 300-VI window."""
import re, sys

PATS = {
    'drawn': r'GFX (\d+) tasks, (\d+) frames shown',
    'ms': r'([\d.]+) ms per task',
    'cmds': r'(\d+) commands',
    'verts': r'(\d+) vertices, ',
    'tris': r'(\d+) triangles \((\d+) culled, (\d+) outside, (\d+) clipped\)',
    'rects': r'(\d+) rectangles, (\d+) batches',
    'tmem': r'(\d+) loads only recorded .*?, (\d+) copied at once',
    'decoded': r'GFX textures: (\d+) decoded',
    'dec_kb': r'(\d+) KB decoded into the cache',
    'scr': r'screen lines copied onto the screen: (\d+) drawn',
    'gi': r'images drawn by the GE in VRAM: (\d+) triangles, (\d+) rectangles, (\d+) loads',
    'mix': r'mix the screen under them: (\d+) drawn',
    'dfill': r'(\d+) partial depth fills',
    'skip_ms': r'\(the TV kept the frame before; ([\d.]+) ms to decide\)',
    'game': r'CPU by game thread \(ms per game frame\): (.*)',
    'real': r'real ([\d.]+) ms',
    'slept': r'slept ([\d.]+) ms',
    'hold': r'([\d.]+) ms waiting for the frame before',
}

def windows(path):
    out, cur = [], {}
    for line in open(path, errors='replace'):
        m = re.match(r'\s*[\d.]+ (f\d+) T\d+\s+PERF (.*)', line)
        if not m:
            continue
        f, body = m.group(1), m.group(2)
        if body.startswith('window VI'):
            if cur:
                out.append(cur)
            a, b = re.match(r'window VI (\d+)-(\d+)', body).groups()
            cur = {'f': f, 'vis': int(b) - int(a)}
        for k, p in PATS.items():
            mm = re.search(p, body)
            if not mm:
                continue
            if k == 'game':
                g = 0.0
                for t, v in re.findall(r'T(\d+) ([\d.]+)', mm.group(1)):
                    if t != '17':
                        g += float(v)
                cur['game'] = g
            elif k == 'drawn':
                cur['tasks'], cur['drawn'] = int(mm.group(1)), int(mm.group(2))
            elif k == 'tris':
                cur['tris'], cur['culled'], cur['outside'], cur['clipped'] = map(int, mm.groups())
            elif k == 'rects':
                cur['rects'], cur['batches'] = map(int, mm.groups())
            elif k == 'tmem':
                cur['tmem_rec'], cur['tmem_now'] = map(int, mm.groups())
            elif k == 'gi':
                cur['gi_tris'], cur['gi_rects'], cur['gi_loads'] = map(int, mm.groups())
            elif k in ('ms', 'real', 'slept', 'skip_ms', 'hold'):
                cur.setdefault(k, float(mm.group(1)))
            else:
                cur[k] = int(mm.group(1))
    if cur:
        out.append(cur)
    return [w for w in out if w.get('drawn')]

if __name__ == '__main__':
    for w in windows(sys.argv[1]):
        print(w)
