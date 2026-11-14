#!/usr/bin/env python3
"""Bit-exactness check: src/vp8fast.c vs the system libwebp (YUV output).

Builds a host shared library from vp8fast.c, encodes many synthetic images
with many encoder settings (Pillow + ImageMagick/libwebp) and compares the
decoded Y/U/V planes byte for byte against libwebp's WebPDecodeYUV.
Also times both decoders on the host (relative numbers only; the PSP differs).
"""
import ctypes as C, io, os, subprocess, sys, tempfile, time, random
import numpy as np
from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, '..', 'src')
LIB = os.path.join(tempfile.gettempdir(), 'vp8fast_test.so')
subprocess.check_call(['gcc', '-O2', '-shared', '-fPIC', '-Wall', '-Wextra', '-std=c99',
                       '-fno-strict-aliasing', '-o', LIB, os.path.join(SRC, 'vp8fast.c')])
fast = C.CDLL(LIB)
ref = C.CDLL('/usr/lib/x86_64-linux-gnu/libwebp.so.7')

class Info(C.Structure):
    _fields_ = [('width', C.c_int), ('height', C.c_int), ('has_alpha', C.c_int),
                ('lossless', C.c_int), ('animated', C.c_int),
                ('vp8', C.c_void_p), ('vp8_size', C.c_size_t)]
class Frame(C.Structure):
    _fields_ = [('width', C.c_int), ('height', C.c_int), ('mb_w', C.c_int), ('mb_h', C.c_int),
                ('y', C.c_void_p), ('u', C.c_void_p), ('v', C.c_void_p),
                ('y_stride', C.c_int), ('uv_stride', C.c_int), ('mem', C.c_void_p)]
fast.vp8f_webp_info.argtypes = [C.c_char_p, C.c_size_t, C.POINTER(Info)]
fast.vp8f_decode.argtypes = [C.c_void_p, C.c_size_t, C.c_int, C.POINTER(Frame)]
fast.vp8f_free.argtypes = [C.POINTER(Frame)]
fast.vp8f_error.restype = C.c_char_p
ref.WebPDecodeYUV.restype = C.c_void_p
ref.WebPDecodeYUV.argtypes = [C.c_char_p, C.c_size_t, C.POINTER(C.c_int), C.POINTER(C.c_int),
                              C.POINTER(C.c_void_p), C.POINTER(C.c_void_p),
                              C.POINTER(C.c_int), C.POINTER(C.c_int)]
ref.WebPFree.argtypes = [C.c_void_p]

def planes(ptr, stride, w, h):
    return np.ctypeslib.as_array((C.c_uint8 * (stride * h)).from_address(ptr)).reshape(h, stride)[:, :w].copy()

def decode_ref(data):
    w, h, s, uvs = C.c_int(), C.c_int(), C.c_int(), C.c_int()
    u, v = C.c_void_p(), C.c_void_p()
    y = ref.WebPDecodeYUV(data, len(data), C.byref(w), C.byref(h), C.byref(u), C.byref(v), C.byref(s), C.byref(uvs))
    if not y: return None
    cw, ch = (w.value + 1) // 2, (h.value + 1) // 2
    out = (planes(y, s.value, w.value, h.value), planes(u.value, uvs.value, cw, ch), planes(v.value, uvs.value, cw, ch))
    ref.WebPFree(y)
    return out

def decode_fast(data, skip_lf=0):
    info = Info()
    if not fast.vp8f_webp_info(data, len(data), C.byref(info)): return None, 'info'
    f = Frame()
    if not fast.vp8f_decode(info.vp8, info.vp8_size, skip_lf, C.byref(f)):
        return None, fast.vp8f_error().decode()
    cw, ch = (f.width + 1) // 2, (f.height + 1) // 2
    out = (planes(f.y, f.y_stride, f.width, f.height), planes(f.u, f.uv_stride, cw, ch), planes(f.v, f.uv_stride, cw, ch))
    fast.vp8f_free(C.byref(f))
    return out, None

def synth(w, h, kind, rng):
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float32)
    if kind == 'photo':
        img = np.stack([128 + 100 * np.sin(xx / 17 + i) * np.cos(yy / (11 + 3 * i)) for i in range(3)], -1)
        img += rng.normal(0, 14, img.shape)
        for _ in range(6):
            x0, y0 = rng.integers(0, w), rng.integers(0, h)
            r = rng.integers(3, max(4, min(w, h) // 2 + 3))
            m = ((xx - x0) ** 2 + (yy - y0) ** 2) < r * r
            img[m] = rng.integers(0, 255, 3)
    elif kind == 'manga':
        base = (np.sin(xx / 3.0) * np.sin(yy / 3.0) > 0.2) * 255.0
        base[(xx.astype(int) // 40 + yy.astype(int) // 40) % 2 == 0] = 255
        base += rng.normal(0, 6, base.shape)
        img = np.stack([base] * 3, -1)
    elif kind == 'noise':
        img = rng.integers(0, 255, (h, w, 3)).astype(np.float32)
    else:  # flat with a few edges
        img = np.full((h, w, 3), 200, np.float32)
        img[h // 3:, w // 2:] = [30, 90, 160]
    return Image.fromarray(np.clip(img, 0, 255).astype(np.uint8), 'RGB')

def im_encode(img, opts):
    with tempfile.TemporaryDirectory() as d:
        a, b = os.path.join(d, 'a.png'), os.path.join(d, 'b.webp')
        img.save(a)
        cmd = ['convert', a]
        for k, v in opts.items(): cmd += ['-define', 'webp:%s=%s' % (k, v)]
        cmd += ['-quality', str(opts.get('q', 75)), b]
        subprocess.check_call(cmd)
        return open(b, 'rb').read()

def main():
    rng = np.random.default_rng(1234)
    random.seed(7)
    cases = []
    sizes = [(1, 1), (2, 3), (15, 17), (16, 16), (17, 16), (33, 47), (64, 64), (100, 37), (129, 130),
             (250, 350), (400, 556), (500, 713)]
    for (w, h) in sizes:
        for kind in ('photo', 'manga', 'noise', 'flat'):
            img = synth(w, h, kind, rng)
            for q in (5, 30, 75, 95, 100):
                for m in (0, 4, 6):
                    b = io.BytesIO(); img.save(b, 'WEBP', quality=q, method=m)
                    cases.append(('pil %dx%d %s q%d m%d' % (w, h, kind, q, m), b.getvalue()))
    imgs = [synth(333, 301, k, rng) for k in ('photo', 'manga', 'noise')]
    optsets = [dict(partitions=p, segments=s, **{'filter-strength': fs, 'filter-sharpness': sh, 'filter-type': ft})
               for p in (0, 1, 2, 3) for s in (1, 2, 4) for fs in (0, 20, 100) for sh in (0, 3, 7) for ft in (0, 1)]
    random.shuffle(optsets)
    for o in optsets[:90]:
        o = dict(o); o['q'] = random.choice([20, 60, 90]); o['sns-strength'] = random.choice([0, 50, 100])
        o['autofilter'] = random.choice([0, 1])
        img = random.choice(imgs)
        try: cases.append(('im %s' % o, im_encode(img, o)))
        except Exception as e: print('encode failed', o, e)
    bad = 0
    for name, data in cases:
        r = decode_ref(data)
        f, err = decode_fast(data)
        if r is None:
            print('ref failed', name); continue
        if f is None:
            print('FAST FAILED', name, err); bad += 1; continue
        for pn, a, b in zip('YUV', f, r):
            if a.shape != b.shape or not np.array_equal(a, b):
                nd = int((a != b).sum()) if a.shape == b.shape else -1
                print('MISMATCH', name, pn, 'diff px', nd); bad += 1; break
    print('cases', len(cases), 'failures', bad)
    # loop-filter skip sanity: must still decode, differing only slightly
    d = [c for c in cases if 'photo' in c[0]][5][1]
    a, _ = decode_fast(d, 0); b, _ = decode_fast(d, 1)
    print('skip-LF max |dY| = %d' % int(np.abs(a[0].astype(int) - b[0].astype(int)).max()))
    # timing (host, relative)
    big = synth(500, 713, 'photo', rng); bio = io.BytesIO(); big.save(bio, 'WEBP', quality=75, method=4)
    d = bio.getvalue()
    t = time.time(); [decode_fast(d) for _ in range(30)]; tf = (time.time() - t) / 30
    t = time.time(); [decode_ref(d) for _ in range(30)]; tr = (time.time() - t) / 30
    print('host timing 500x713: vp8fast %.2f ms, libwebp(C+SIMD, incl. python copies) %.2f ms' % (tf * 1e3, tr * 1e3))
    return 1 if bad else 0

if __name__ == '__main__':
    sys.exit(main())
