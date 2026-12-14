"""Compare two 24-bit PNG frames of the SNES picture (BizHawk screenshot vs the runner's frame_N.png).

usage: python3 -I cmp_frames.py A.png B.png [--diff OUT.png]

The two sides expand the PPU's 5-bit channels differently (BizHawk: round(v*255/31); the runner: v<<3 | v>>2, so
cec500 against cec600), which makes a raw comparison show a uniform one-step difference. This reports both the raw
differing pixels and the differing pixels after reducing each channel back to 5 bits, which is the real picture
difference. Needs Pillow and numpy.
"""
import sys
import numpy as np
from PIL import Image

def load(path):
    return np.array(Image.open(path).convert('RGB')).astype(int)

def main(argv):
    if len(argv) < 3:
        sys.exit(__doc__)
    a, b = load(argv[1]), load(argv[2])
    if a.shape != b.shape:
        sys.exit('size differs: %s vs %s' % (a.shape, b.shape))
    q = lambda x: np.rint(x * 31 / 255).astype(int)
    raw = (a != b).any(2)
    d5 = (q(a) != q(b)).any(2)
    n = raw.size
    print('raw differing pixels   %6d (%.2f%%)' % (raw.sum(), 100.0 * raw.sum() / n))
    print('5-bit differing pixels %6d (%.2f%%)' % (d5.sum(), 100.0 * d5.sum() / n))
    if d5.any():
        ys, xs = np.nonzero(d5)
        print('rows %d-%d, cols %d-%d, %d rows affected' % (ys.min(), ys.max(), xs.min(), xs.max(), len(set(ys))))
    if '--diff' in argv:
        out = np.zeros(a.shape, np.uint8)
        out[d5] = 255
        Image.fromarray(out).save(argv[argv.index('--diff') + 1])

main(sys.argv)
