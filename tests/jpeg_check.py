#!/usr/bin/env python3
"""src/jpegfast.c vs libjpeg (through Pillow): exact for 4:4:4/gray planes,
close for subsampled colour and for reduced-size (1/2, 1/4, 1/8) decoding."""
import ctypes as C, io, os, subprocess, tempfile, sys
import numpy as np
from PIL import Image
HERE = os.path.dirname(os.path.abspath(__file__))
LIB = os.path.join(tempfile.gettempdir(), 'jpegfast_test.so')
subprocess.check_call(['gcc', '-O2', '-shared', '-fPIC', '-Wall', '-std=c99', '-o', LIB,
                       os.path.join(HERE, '..', 'src', 'jpegfast.c')])
L = C.CDLL(LIB)
class Info(C.Structure): _fields_ = [('width', C.c_int), ('height', C.c_int), ('ncomp', C.c_int)]
class Planes(C.Structure):
    _fields_ = [('ncomp', C.c_int), ('denom', C.c_int), ('width', C.c_int), ('height', C.c_int),
                ('plane', C.c_void_p * 3), ('stride', C.c_int * 3), ('cw', C.c_int * 3), ('ch', C.c_int * 3), ('ex', C.c_float * 3), ('ey', C.c_float * 3)]
L.jpegf_info.argtypes = [C.c_char_p, C.c_size_t, C.POINTER(Info)]
L.jpegf_arena_bytes.restype = C.c_size_t
L.jpegf_arena_bytes.argtypes = [C.POINTER(Info), C.c_int]
L.jpegf_decode.argtypes = [C.c_char_p, C.c_size_t, C.c_int, C.POINTER(Planes), C.c_void_p, C.c_size_t, C.POINTER(C.c_char_p)]

def decode(data, denom):
    info = Info()
    if not L.jpegf_info(data, len(data), C.byref(info)): return None, 'unsupported'
    n = L.jpegf_arena_bytes(C.byref(info), denom)
    arena = C.create_string_buffer(n)
    out = Planes(); err = C.c_char_p()
    if not L.jpegf_decode(data, len(data), denom, C.byref(out), arena, n, C.byref(err)):
        return None, err.value.decode()
    pl = []
    for i in range(out.ncomp):
        a = np.ctypeslib.as_array((C.c_uint8 * (out.stride[i] * 4096)).from_address(out.plane[i])) if False else None
        h_rows = out.ch[i]
        buf = (C.c_uint8 * (out.stride[i] * h_rows)).from_address(out.plane[i])
        pl.append(np.frombuffer(buf, np.uint8).reshape(h_rows, out.stride[i])[:, :out.cw[i]].copy())
    return pl, (out.width, out.height)

rng = np.random.default_rng(4)
def synth(w, h):
    yy, xx = np.mgrid[0:h, 0:w]
    a = np.stack([128 + 100 * np.sin(xx / (9 + k)) * np.cos(yy / (7 + 2 * k)) + rng.normal(0, 12, xx.shape) for k in range(3)], -1)
    a[h // 3: h // 3 + 5] = 255; a[:, w // 2: w // 2 + 3] = 0
    return Image.fromarray(np.clip(a, 0, 255).astype(np.uint8))

bad = 0; n = 0
for (w, h) in [(8, 8), (17, 9), (64, 64), (100, 37), (257, 131), (400, 556)]:
    base = synth(w, h)
    for q in (20, 75, 95):
        for sub in (0, 1, 2):                       # 4:4:4, 4:2:2, 4:2:0
            for opt in (False, True):
                b = io.BytesIO(); base.save(b, 'JPEG', quality=q, subsampling=sub, optimize=opt); d = b.getvalue()
                pl, meta = decode(d, 1); n += 1
                if pl is None: print('FAIL', w, h, q, sub, meta); bad += 1; continue
                ref = Image.open(io.BytesIO(d)); ref.draft('YCbCr', ref.size); ref = ref.convert('YCbCr') if ref.mode != 'YCbCr' else ref
                ra = np.array(ref)
                for c in range(3):
                    if sub == 0:
                        if not np.array_equal(pl[c], ra[:, :, c]): print('PLANE MISMATCH', w, h, q, sub, c, int(np.abs(pl[c].astype(int) - ra[:, :, c]).max())); bad += 1
                    elif c == 0 and not np.array_equal(pl[0], ra[:, :, 0]):
                        print('LUMA MISMATCH', w, h, q, sub); bad += 1
        g = base.convert('L'); b = io.BytesIO(); g.save(b, 'JPEG', quality=q); d = b.getvalue()
        pl, meta = decode(d, 1); n += 1
        if pl is None or not np.array_equal(pl[0], np.array(Image.open(io.BytesIO(d)))): print('GRAY MISMATCH', w, h, q); bad += 1
print('full-size cases', n, 'failures', bad)
# reduced decoding vs libjpeg draft
big = synth(500, 713); b = io.BytesIO(); big.save(b, 'JPEG', quality=80, subsampling=2); d = b.getvalue()
for denom in (2, 4, 8):
    pl, (ow, oh) = decode(d, denom)
    r = Image.open(io.BytesIO(d)); r.draft('RGB', (500 // denom, 713 // denom)); r = r.convert('YCbCr')
    ra = np.array(r)
    h = min(ra.shape[0], pl[0].shape[0]); w = min(ra.shape[1], pl[0].shape[1])
    dd = np.abs(pl[0][:h, :w].astype(int) - ra[:h, :w, 0].astype(int))
    print('1/%d luma vs libjpeg draft: size %dx%d vs %dx%d  max|d|=%d mean|d|=%.2f' % (denom, ow, oh, r.size[0], r.size[1], dd.max(), dd.mean()))
sys.exit(1 if bad else 0)
