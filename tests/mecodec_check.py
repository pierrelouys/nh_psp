#!/usr/bin/env python3
"""mecodec_run (the code that runs on the ME) under a private arena with
malloc forbidden: WebP output must equal the main-CPU path, JPEG must match libjpeg."""
import io, os, subprocess, sys, tempfile
import numpy as np
from PIL import Image
drv = sys.argv[1]; harness = sys.argv[2]
rng = np.random.default_rng(11)
def run(binary, data, mw, mh, extra=()):
    with tempfile.TemporaryDirectory() as d:
        i, o = os.path.join(d, 'in'), os.path.join(d, 'out'); open(i, 'wb').write(data)
        cmd = [binary, i, str(mw), str(mh), o] + list(extra)
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode: return None, (r.stdout + r.stderr).strip()
        w, h = map(int, r.stdout.split()[:2])
        return np.fromfile(o, np.uint8).reshape(h, w, 4), r.stdout.strip()
def img(w, h):
    yy, xx = np.mgrid[0:h, 0:w]
    a = np.stack([128 + 100 * np.sin(xx / (11 + k)) * np.cos(yy / (9 + k)) + rng.normal(0, 8, xx.shape) for k in range(3)], -1)
    return Image.fromarray(np.clip(a, 0, 255).astype(np.uint8))
bad = 0
print('== WebP: ME job vs main-CPU path (must be identical)')
for (w, h, mw, mh) in [(400, 556, 0, 0), (400, 556, 480, 272), (500, 713, 96, 96), (1280, 1810, 0, 0), (1280, 1810, 480, 272), (97, 33, 96, 96), (1, 1, 0, 0)]:
    b = io.BytesIO(); img(w, h).save(b, 'WEBP', quality=70, method=4); data = b.getvalue()
    me, info = run(drv, data, mw, mh); cpu, _ = run(harness, data, mw, mh, ['1'])
    ok = me is not None and cpu is not None and me.shape == cpu.shape and np.array_equal(me, cpu)
    print('%-9s max=%dx%d -> %s  %s' % ('%dx%d' % (w, h), mw, mh, 'IDENTICAL' if ok else 'DIFFERENT', info)); bad += not ok
print('== JPEG: ME job vs libjpeg (Pillow) after the same resize')
for (w, h, mw, mh, sub) in [(400, 556, 0, 0, 2), (500, 713, 96, 96, 2), (640, 900, 480, 272, 2), (300, 200, 96, 96, 0), (333, 222, 0, 0, 1)]:
    b = io.BytesIO(); img(w, h).save(b, 'JPEG', quality=85, subsampling=sub); data = b.getvalue()
    me, info = run(drv, data, mw, mh)
    if me is None: print('FAIL', info); bad += 1; continue
    ref = Image.open(io.BytesIO(data)).convert('RGB')
    ref = ref.resize((me.shape[1], me.shape[0]), Image.LANCZOS) if ref.size != (me.shape[1], me.shape[0]) else ref
    d = np.abs(me[..., :3].astype(int) - np.array(ref).astype(int))
    print('%-9s max=%dx%d sub=%d -> %dx%d mean|d|=%.2f p99=%d  %s' % ('%dx%d' % (w, h), mw, mh, sub, me.shape[1], me.shape[0], d.mean(), np.percentile(d, 99), info))
    bad += d.mean() > 4
sys.exit(1 if bad else 0)
