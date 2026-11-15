#!/usr/bin/env python3
"""Media Engine host glue under simulation: ME results == CPU results, async API,
and the failure path (a hung ME times out and the CPU decoder takes over)."""
import io, os, subprocess, sys, tempfile
import numpy as np
from PIL import Image
cpu, me = sys.argv[1], sys.argv[2]
rng = np.random.default_rng(2)
def mk(w, h, fmt, **kw):
    yy, xx = np.mgrid[0:h, 0:w]
    a = np.stack([128 + 100 * np.sin(xx / (13 + k)) * np.cos(yy / (9 + k)) + rng.normal(0, 6, xx.shape) for k in range(3)], -1)
    b = io.BytesIO(); Image.fromarray(np.clip(a, 0, 255).astype(np.uint8)).save(b, fmt, **kw); return b.getvalue()
def run(binary, data, mw, mh, env=None, reps=1):
    with tempfile.TemporaryDirectory() as d:
        i, o = os.path.join(d, 'in'), os.path.join(d, 'out'); open(i, 'wb').write(data)
        r = subprocess.run([binary, i, str(mw), str(mh), o, str(reps)], capture_output=True, text=True, env=dict(os.environ, DIAG='1', **(env or {})))
        out = np.fromfile(o, np.uint8) if r.returncode == 0 and os.path.exists(o) else None
        return out, r.stdout, r.stderr
bad = 0
for (w, h, mw, mh) in [(500, 713, 96, 96), (400, 556, 480, 272), (1280, 1810, 0, 0), (97, 33, 96, 96)]:
    data = mk(w, h, 'WEBP', quality=70, method=4)
    a, _, _ = run(cpu, data, mw, mh)
    b, so, se = run(me, data, mw, mh, {'ASYNC': '1'})
    ok = a is not None and b is not None and np.array_equal(a, b) and 'ME job ok' in se
    print('async ME vs CPU  %dx%d max=%dx%d: %s' % (w, h, mw, mh, 'identical' if ok else 'MISMATCH')); bad += not ok
data = mk(500, 713, 'WEBP', quality=70, method=4)
a, _, _ = run(cpu, data, 96, 96)
b, so, se = run(me, data, 96, 96, {'ME_SIM_HANG': '1', 'ME_SIM_TIMEOUT_MS': '300'}, reps=3)
ok = b is not None and np.array_equal(a, b) and 'timed out' in se and se.count('ME job started') == 1
print('hung ME -> job fails visibly after the timeout, later decodes run on the CPU: %s' % ('ok' if ok else 'FAILED')); bad += not ok
b, so, se = run(me, data, 96, 96, {'ME_SIM_DELAY_MS': '120'}, reps=2)
ok = b is not None and np.array_equal(a, b)
print('slow ME (120 ms/job) still correct: %s' % ('ok' if ok else 'FAILED')); bad += not ok
sys.exit(1 if bad else 0)
