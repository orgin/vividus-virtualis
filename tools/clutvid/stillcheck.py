#!/usr/bin/python3
# stillcheck.py IMAGE K: compares a screendump with clutvid still's picture (x*7 + y*13) through
# palette K (1 or 2); prints mismatches, their bounding box, and a sample
import sys
from PIL import Image
im = Image.open(sys.argv[1]).convert('RGB'); k = int(sys.argv[2])
W, H = im.size; px = im.load()
def pal(i):
    return (i, (i * 5) & 255, 255 - i) if k == 1 else (255 - i, i, (i * 3) & 255)
bad = 0; box = [W, H, -1, -1]; ex = []
for y in range(H):
    for x in range(W):
        want = pal((x * 7 + y * 13) & 255)
        if px[x, y] != want:
            bad += 1
            box = [min(box[0], x), min(box[1], y), max(box[2], x), max(box[3], y)]
            if len(ex) < 4: ex.append((x, y, px[x, y], want))
print(f'{sys.argv[1]} {W}x{H} palette {k}: {bad} pixels differ' + (f', box {box}, e.g. {ex}' if bad else ''))
