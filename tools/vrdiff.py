"""Where does the VR reconstruction differ from the game's own picture? (missing / untextured polygons)

vrdiff.py prefix shot.bmp capdump.txt [out.png]
  prefix_cam.bmp : the reconstruction seen by exactly the game camera (PSXVR_PREVIEW_CAM=1 with --preview3d prefix)
  prefix_hud.bmp : the 2D overlay (excluded from the comparison)
  shot.bmp       : the game's picture of the same frame (--shot)
  capdump.txt    : --capdump of the same frame
Prints how many pixels differ and, for each game primitive covering them, its attributes."""
import re
import sys
from collections import Counter, defaultdict

import numpy as np
from PIL import Image

prefix, shot, cap = sys.argv[1], sys.argv[2], sys.argv[3]
out = sys.argv[4] if len(sys.argv) > 4 else None
g = np.asarray(Image.open(shot).convert('RGB')).astype(int)              # 512 x 240
v = np.asarray(Image.open(prefix + '_cam.bmp').convert('RGB').resize((g.shape[1], g.shape[0]), Image.BOX)).astype(int)
hud = np.asarray(Image.open(prefix + '_hud.bmp').convert('RGB')).astype(int)
hud_bg = hud[-1, -1]
hud_mask = np.abs(hud - hud_bg).sum(2) > 0
# grow the HUD mask a little (its edges)
hm = hud_mask.copy()
for dy in (-2, -1, 0, 1, 2):
    for dx in (-2, -1, 0, 1, 2):
        hm |= np.roll(np.roll(hud_mask, dy, 0), dx, 1)
d = np.abs(g - v).sum(2)
bad = (d > 120) & ~hm
# only solid areas (not 1-pixel edge differences): a pixel counts when most of its 3x3 neighbours differ too
nb = sum(np.roll(np.roll(bad, dy, 0), dx, 1).astype(int) for dy in (-1, 0, 1) for dx in (-1, 0, 1))
solid = bad & (nb >= 6)
print('pixels compared %d, differing %d, in solid areas %d' % ((~hm).sum(), bad.sum(), solid.sum()))

prims = []
for line in open(cap):
    if not re.match(r'\s*\d+ k', line):
        continue
    verts = re.findall(r'\(([-\d]+),([-\d]+)\)(\[[^\]]*\]|<[^>]*>|H\[[^\]]*\]|\{[^}]*\})', line)
    if len(verts) < 3:
        continue
    off = re.search(r'off (-?\d+),(-?\d+)', line)
    ox, oy = int(off.group(1)), int(off.group(2))
    prims.append((int(line.split()[0]), [(int(a) - ox, int(b) - oy) for a, b, _ in verts], verts, line))


def inside(px, py, P):
    for tr in ([(0, 1, 2), (1, 3, 2)] if len(P) == 4 else [(0, 1, 2)]):
        (x0, y0), (x1, y1), (x2, y2) = [P[i] for i in tr]
        den = (x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0)
        if den == 0:
            continue
        a1 = ((x1 - px) * (y2 - py) - (x2 - px) * (y1 - py)) / den
        a2 = ((x2 - px) * (y0 - py) - (x0 - px) * (y2 - py)) / den
        if a1 >= -0.02 and a2 >= -0.02 and 1 - a1 - a2 >= -0.02:
            return True
    return False


ys, xs = np.nonzero(solid)
hits = Counter()
info = {}
for x, y in list(zip(xs, ys))[::3]:
    top = None
    for i, P, verts, line in prims:
        if 'HIDDEN' in line:
            continue
        if inside(x + 0.5, y + 0.5, P):
            top = (i, verts, line)
    if top is None:
        hits['(no game primitive: background)'] += 1
        continue
    i, verts, line = top
    tags = ''.join('3' if t.startswith('[') else 'h' if t.startswith('H') else 'd' if t.startswith('<') else '2' for _, _, t in verts)
    tp = re.search(r'tp (\w+)', line).group(1)
    semi = re.search(r'semi(\d)', line).group(1)
    tex = re.search(r'tex(\d)', line).group(1)
    pcs = ','.join(sorted(set(re.findall(r'@([0-9a-f]+)', line))))
    zs = [float(z) for z in re.findall(r'\[[-\d]+ [-\d]+ ([-\d]+) @', line)]
    key = 'prim %d tp %s tex%s semi%s verts %s pcs %s z %s' % (i, tp, tex, semi, tags, pcs, ('%d..%d' % (min(zs), max(zs))) if zs else '-')
    hits[key] += 1
for k, n in hits.most_common(25):
    print('%5d  %s' % (n * 3, k))
if out:
    im = np.concatenate([g, v, np.dstack([solid * 255, bad * 120, hm * 60])], 0).astype(np.uint8)
    Image.fromarray(im).resize((g.shape[1] * 2, g.shape[0] * 6), Image.NEAREST).save(out)
