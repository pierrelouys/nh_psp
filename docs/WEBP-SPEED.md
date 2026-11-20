# WebP speed work

## What the PSPLink logs said

| stage (222 MHz run) | time | note |
|---|---|---|
| list thumbnail, 500x713 lossy WebP -> 96 px | 230-290 ms codec + 37 ms resize | 4 per page, competes with the TLS worker threads for the single CPU |
| reader preview, 400x556 -> 196x272 | 337 ms codec, **2595 ms resize** | the Lanczos sink: int64 maths, 3 divisions per tap, 64-bit divides per output pixel |
| reader preview, 400x248 (no scaling) | 166 ms | plus a no-op pass (see below) |
| "boosted" clock | cpu=222 bus=111 before **and** after | the 333 MHz request never took effect |

## What changed

1. **`src/vp8fast.c` - own VP8 key-frame decoder** (primary WebP path).
   Bit-exact with libwebp (`tests/vp8_check.py`, 810 encodes: sizes 1x1..500x713,
   q5..q100, methods 0/4/6, 1-8 token partitions, 1-4 segments, simple + normal
   loop filter, sharpness, SNS). Fuzzed under ASan/UBSan (`tests/fuzz.c`).
   PSP-oriented design: 1 KB work buffer that lives in the 16 KB D-cache, one
   macroblock row decoded then loop-filtered while hot, 3-byte bit-reader
   refills with `clz` renormalisation, DC-only / 3-coefficient inverse
   transforms, no divisions, no 64-bit maths. It produces **Y/U/V only**.
   Anything it does not handle (alpha, animation, lossless, a stream it
   rejects) returns "unsupported" and the old tiny-webp path runs, so nothing
   regresses. Build with `-DNH_NO_VP8FAST` to switch it off.
2. **Output straight from YUV** (`src/imgscale.c`): when the result is smaller
   than the source, Y, U and V are resampled as 8-bit planes (box average for
   >=3x reductions, Lanczos-3 otherwise) and only the *output* pixels are
   converted to RGB. Resizing 1.5 planes of bytes replaces 4 channels of
   premultiplied RGBA, and the 4-byte-per-pixel RGBA intermediate is gone
   (a 2 MP page needs ~3 MB instead of ~8 MB while decoding).
3. **Loop filter is skipped** for thumbnails and whenever the output is >=3x
   smaller than the source (deblocking is invisible there; ~20-30 % of VP8
   decode time). Full-size 1:1 pages still get the normal filter.
4. **Removed a dead full-image pass**: tiny-webp's RGBA bytes already *are* the
   `0xAABBGGRR` word `image_pack_pixel()` builds on little-endian, so
   `image_webp_rgba_to_native_inplace()` rewrote every pixel with itself.
5. **Lanczos sink (JPEG-CPU / PNG / alpha WebP)**: int32 instead of int64,
   opaque rows skip premultiply + un-premultiply (no per-tap and per-pixel
   divisions), only the touched output rows are visited. Output is identical
   to the old code (max diff 0 in `tests/pipeline_check.py`).
6. **No clock boost.** The 333 MHz request is gone: the clock cannot be changed while WLAN is active,
   so the app stays at 222/111 MHz and all timings in this document are for that clock.
7. **PNG thumbnails are requested as `<name>.png.webp`** (decoded on the Media Engine); the original PNG is
   the fallback on download or decode failure. `diag.log` prints `PNG stages ...` (header, sink init,
   libpng row reads, resize sink, finish) for every CPU PNG decode.
8. **Lanczos weight set-up in single precision** (`image_axis_init`, CPU resize sink). The weights were built
   with double `sin()` (software on the PSP FPU): 1286 ms of a 1984 ms PNG preview (400x565 -> 193x272).
   Now one `sinf()` per tap (sinc(x)*sinc(x/3) via sin(3a) = s*(3-4s^2)), computed once per tap and
   normalised from a scratch array. Tap geometry is unchanged and every weight row still sums to 16384; weights
   differ from the old ones by at most 2/16384 (535 of 74758 checked weights), i.e. at most a level in the output.

## What is verified and what is not

Verified on a PC: bit-exactness vs libwebp, no crashes on corrupt input,
resize accuracy vs Pillow, identical PNG resize output, the whole `image.c`
path through `tests/host/` (PSP stubs).
**Not verified on hardware** (no PSP toolchain/device here): the actual
speedup. By operation count the preview resize drops from ~2.6 s to roughly
0.1 s; the decoder gain is expected, not measured. Compare the new
`WEBP stages ... path=VP8FAST-*` lines in `diag.log` against the table above.
Chroma is replicated (nearest) instead of libwebp's "fancy" interpolation,
which is imperceptible on manga but differs from libwebp by ~2 levels on
saturated colour edges.

## Next ideas (not done, in order of payoff)

* **Decode on the Media Engine** (`docs` psp-media-engine-custom-core / MIST):
  thumbnails are perfect decoupled work. `vp8fast` has no globals besides
  read-only tables and no syscalls, so it can run on the ME with the buffers
  in uncached memory while Allegrex keeps doing TLS. Needs the kernel PRX,
  breaks PPSSPP, cache coherence must be handled - hence not done blind.
* **Lower-priority decode thread** so TLS handshakes win the CPU, or decode
  the next reader page while the current one is shown (the survival guide's
  "pipelines, not functions").
* **VFPU** for the YUV->RGB loop and the plane scalers' MAC loops.
* Compile `vp8fast.c` / `imgscale.c` with different `-O` levels and pin the
  hot functions (the guide notes `-O3`/`-Os` are not always faster; measure).
* The list pages are network-bound (TLS 1.3-4 s per connection in the logs);
  keep-alive / connection reuse will beat any decoder gain there.

## Regenerating tables / running the tests

    python3 tools/gen_vp8_tables.py /usr/lib/x86_64-linux-gnu/libwebp.so.7 > src/vp8_tables.h
    sh tests/run_all.sh
