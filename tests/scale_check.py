#!/usr/bin/env python3
"""imgscale.c vs Pillow's Lanczos/box resize (accuracy) plus host timing."""
import ctypes as C, os, subprocess, tempfile, time
import numpy as np
from PIL import Image
HERE = os.path.dirname(os.path.abspath(__file__))
LIB = os.path.join(tempfile.gettempdir(), 'imgscale_test.so')
subprocess.check_call(['gcc', '-O2', '-shared', '-fPIC', '-std=c99', '-o', LIB,
                       os.path.join(HERE, '..', 'src', 'imgscale.c'), '-lm'])
L = C.CDLL(LIB)
L.imgscale_plane.argtypes = [C.c_void_p, C.c_int, C.c_int, C.c_int, C.c_void_p, C.c_int, C.c_int, C.c_int, C.c_int]
def run(a, dw, dh, mode):
    h, w = a.shape
    a = np.ascontiguousarray(a); out = np.zeros((dh, dw), np.uint8)
    assert L.imgscale_plane(a.ctypes.data, w, w, h, out.ctypes.data, dw, dw, dh, mode)
    return out
rng = np.random.default_rng(3)
yy, xx = np.mgrid[0:1810, 0:1280]
img = (128 + 90 * np.sin(xx / 9.0) * np.cos(yy / 13.0) + rng.normal(0, 10, xx.shape)).clip(0, 255).astype(np.uint8)
img[::40] = 0; img[:, ::55] = 255
for (sw, sh, dw, dh, mode, name, ref) in [(400, 556, 196, 272, 2, 'lanczos 2x', Image.LANCZOS),
                                          (1280, 1810, 192, 272, 2, 'lanczos 6.7x', Image.LANCZOS),
                                          (1280, 1810, 192, 272, 1, 'box 6.7x', Image.BOX),
                                          (500, 713, 67, 96, 1, 'box 7.4x', Image.BOX),
                                          (250, 350, 480, 272, 2, 'lanczos upscale', Image.LANCZOS),
                                          (200, 100, 200, 100, 0, 'identity', Image.LANCZOS)]:
    a = img[:sh, :sw]
    mine = run(a, dw, dh, mode)
    ref_img = np.array(Image.fromarray(a).resize((dw, dh), ref))
    d = np.abs(mine.astype(int) - ref_img.astype(int))
    t = time.time(); [run(a, dw, dh, mode) for _ in range(5)]; ms = (time.time() - t) / 5 * 1e3
    print('%-16s max|d|=%3d mean|d|=%.3f   host %.1f ms' % (name, d.max(), d.mean(), ms))
