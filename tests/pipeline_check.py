#!/usr/bin/env python3
"""Host check of the real image.c pipeline (PSP stubs, tests/host).

usage: pipeline_check.py <new harness> [<old harness>]
 - PNG (opaque + alpha) through the Lanczos sink: new vs old output + timing
 - lossy WebP through image_load_memory: new vs Pillow/libwebp RGB
"""
import io, os, subprocess, sys, tempfile
import numpy as np
from PIL import Image
new = sys.argv[1]; old = sys.argv[2] if len(sys.argv) > 2 else None

def run(binary, data, mw, mh, reps=1):
    with tempfile.TemporaryDirectory() as d:
        i, o = os.path.join(d, 'in'), os.path.join(d, 'out')
        open(i, 'wb').write(data)
        r = subprocess.run([binary, i, str(mw), str(mh), o, str(reps)], capture_output=True, text=True)
        if r.returncode: return None, r.stdout.strip()
        w, h, ms = r.stdout.split(); w, h = int(w), int(h)
        px = np.fromfile(o, np.uint8).reshape(h, w, 4)
        return px, float(ms)

rng = np.random.default_rng(5)
yy, xx = np.mgrid[0:556, 0:400]
base = np.stack([128 + 100 * np.sin(xx / 7 + k) * np.cos(yy / 11) + rng.normal(0, 12, xx.shape) for k in range(3)], -1)
rgb = Image.fromarray(np.clip(base, 0, 255).astype(np.uint8))
rgba_arr = np.dstack([np.array(rgb), np.clip(xx * 255 // 400, 0, 255).astype(np.uint8)])
rgba = Image.fromarray(rgba_arr, 'RGBA')
def png(im): b = io.BytesIO(); im.save(b, 'PNG'); return b.getvalue()

print('== PNG through the resize sink (400x556 -> fit 480x272)')
for name, im in (('opaque', rgb), ('alpha', rgba)):
    n, tn = run(new, png(im), 480, 272, 3)
    if old:
        o, to = run(old, png(im), 480, 272, 3)
        d = np.abs(n.astype(int) - o.astype(int))
        print('%-7s new %.1f ms | old %.1f ms | speedup %.1fx | max|d|=%d mean|d|=%.4f' % (name, tn, to, to / max(tn, 0.01), d.max(), d.mean()))
    else:
        print(name, 'new %.1f ms' % tn)

print('== lossy WebP through image_load_memory')
for (w, h, q, mw, mh) in [(400, 556, 75, 0, 0), (400, 556, 75, 480, 272), (500, 713, 75, 96, 96),
                          (1280, 1810, 60, 0, 0), (640, 900, 80, 480, 272), (331, 129, 90, 96, 96)]:
    yy, xx = np.mgrid[0:h, 0:w]
    img = np.stack([128 + 100 * np.sin(xx / 17 + k) * np.cos(yy / 13) + rng.normal(0, 8, xx.shape) for k in range(3)], -1)
    im = Image.fromarray(np.clip(img, 0, 255).astype(np.uint8))
    b = io.BytesIO(); im.save(b, 'WEBP', quality=q, method=4); data = b.getvalue()
    px, ms = run(new, data, mw, mh, 3)
    if px is None: print('FAIL', ms); continue
    ref = Image.open(io.BytesIO(data)).convert('RGB')
    ref = ref.resize((px.shape[1], px.shape[0]), Image.BOX if px.shape[1] != w else Image.NEAREST) if px.shape[1] != w else ref
    d = np.abs(px[..., :3].astype(int) - np.array(ref).astype(int))
    print('%dx%d q%d max=%dx%d -> %dx%d  %.1f ms  vs libwebp+resize: mean|d|=%.2f p99=%d  alpha all 255: %s' %
          (w, h, q, mw, mh, px.shape[1], px.shape[0], ms, d.mean(), np.percentile(d, 99), bool((px[..., 3] == 255).all())))
