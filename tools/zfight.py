"""Coplanar overlaps in a captured frame (pixels where two world polygons lie at the same depth: they fight in a
depth buffer, while the PS1 just draws the later one on top). zfight.py capdump.txt [tolerance]"""
import re
import sys
from collections import Counter

import numpy as np

cap = sys.argv[1]
tol = float(sys.argv[2]) if len(sys.argv) > 2 else 0.003
tris = []
for line in open(cap):
    if not re.match(r'\s*\d+ k', line) or 'HIDDEN' in line:
        continue
    verts = re.findall(r'\(([-\d]+),([-\d]+)\)\[([-\d]+) ([-\d]+) ([-\d]+) @([0-9a-f]+)', line)
    allv = re.findall(r'\(([-\d]+),([-\d]+)\)', line)
    if len(verts) != len(allv) or len(verts) < 3:
        continue
    off = re.search(r'off (-?\d+),(-?\d+)', line)
    ox, oy = int(off.group(1)), int(off.group(2))
    idx = int(line.split()[0])
    tp = re.search(r'tp (\w+)', line).group(1)
    pc = verts[0][5]
    P = [(int(a) - ox, int(b) - oy, float(z)) for a, b, x, y, z, _ in verts]
    for t in ([(0, 1, 2), (1, 3, 2)] if len(P) == 4 else [(0, 1, 2)]):
        tris.append((idx, tp, pc, [P[i] for i in t]))
W, H = 512, 240
depth = [[[] for _ in range(W)] for _ in range(H)]
for idx, tp, pc, T in tris:
    (x0, y0, z0), (x1, y1, z1), (x2, y2, z2) = T
    if min(z0, z1, z2) <= 1:
        continue
    den = (x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0)
    if den == 0:
        continue
    for y in range(max(0, int(min(y0, y1, y2))), min(H, int(max(y0, y1, y2)) + 1)):
        for x in range(max(0, int(min(x0, x1, x2))), min(W, int(max(x0, x1, x2)) + 1)):
            px, py = x + 0.5, y + 0.5
            a = ((x1 - px) * (y2 - py) - (x2 - px) * (y1 - py)) / den
            b = ((x2 - px) * (y0 - py) - (x0 - px) * (y2 - py)) / den
            c = 1 - a - b
            if a < 0 or b < 0 or c < 0:
                continue
            iz = a / z0 + b / z1 + c / z2  # 1/z is linear on the screen
            depth[y][x].append((1 / iz, idx, tp, pc))
fight = 0
pairs = Counter()
for y in range(H):
    for x in range(W):
        L = sorted(depth[y][x])
        if len(L) < 2:
            continue
        z0 = L[0][0]
        for z, idx, tp, pc in L[1:]:
            if z - z0 <= tol * z0 and idx != L[0][1]:
                fight += 1
                pairs[(L[0][2] + '@' + L[0][3], tp + '@' + pc)] += 1
                break
print('pixels where the nearest two polygons are within %.1f%% of depth: %d' % (tol * 100, fight))
for k, n in pairs.most_common(10):
    print('%6d  %s  vs  %s' % (n, k[0], k[1]))
