"""PS1 TIM image -> PNG (4/8/15 bit; first CLUT): tim2png.py in.TIM out.png [clut_index]"""
import struct
import sys

from PIL import Image


def c15(v):
    return ((v & 31) << 3, ((v >> 5) & 31) << 3, ((v >> 10) & 31) << 3)


def load(path, ci=0):
    d = open(path, 'rb').read()
    flags = struct.unpack_from('<I', d, 4)[0]
    bpp = flags & 3
    off = 8
    clut = []
    if flags & 8:
        ln, cx, cy, cw, ch = struct.unpack_from('<IHHHH', d, off)
        vals = struct.unpack_from('<%dH' % (cw * ch), d, off + 12)
        row = vals[ci * cw:(ci + 1) * cw]
        clut = [c15(v) for v in row]
        off += ln
    ln, x, y, w, h = struct.unpack_from('<IHHHH', d, off)
    px = d[off + 12:off + ln]
    if bpp == 0:
        W = w * 4
        img = Image.new('RGB', (W, h))
        img.putdata([clut[(px[(yy * w * 2) + xx // 2] >> (4 * (xx & 1))) & 15] for yy in range(h) for xx in range(W)])
    elif bpp == 1:
        W = w * 2
        img = Image.new('RGB', (W, h))
        img.putdata([clut[px[yy * w * 2 + xx]] for yy in range(h) for xx in range(W)])
    else:
        img = Image.new('RGB', (w, h))
        img.putdata([c15(struct.unpack_from('<H', px, (yy * w + xx) * 2)[0]) for yy in range(h) for xx in range(w)])
    return img


if __name__ == '__main__':
    load(sys.argv[1], int(sys.argv[3]) if len(sys.argv) > 3 else 0).save(sys.argv[2])
