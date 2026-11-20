# Media Engine decoding

Goal: while the main CPU decodes (or runs TLS for) one image, the Media Engine
decodes another. Built on `third_party/psp-media-engine-custom-core`
(vendored, MIT) - **custom firmware only**. There are no fallbacks: any ME failure
(init, hang, failed job, out of memory) is logged as `FATAL:` in `diag.log` and the app crashes on purpose
(`nh_fatal`). Images the ME cannot handle by design (PNG, GIF, progressive JPEG, ...) still use the CPU
decoders; that is routing, not recovery.

## What runs where

`src/mecodec.c: mecodec_run()` is the only code the ME executes. One job =
parse + decode + resize + colour-convert straight to final `0xAABBGGRR`
pixels:

| format | ME decoder | notes |
|---|---|---|
| lossy WebP (no alpha) | `vp8fast.c` (bit-exact with libwebp) | loop filter skipped when shrunk >=3x |
| baseline / extended-sequential JPEG | `jpegfast.c` (exact vs libjpeg at 1:1) | reduced-size IDCT (1/2, 1/4, 1/8) for thumbnails; progressive -> CPU |
| PNG, alpha WebP, animated, lossless, GIF | CPU as before | not on the ME |

ME-safe means: no `malloc` (all memory from a per-job arena, `mebump.h`), no
writes to globals (the two cores' data caches are not coherent), integer maths
(the Lanczos weight set-up uses float, which the ME's own sample code also
does). `tests/mecodec_driver.c` runs the job with `malloc` aborting, WebP output
is byte-identical to the CPU path.

## Protocol (`src/me_host.c`)

* mailbox + job descriptor in memory accessed only through the uncached alias;
* job buffers (arena, output) are 64-byte aligned with a spare cache line on
  both sides, written back/invalidated on the CPU before submit, invalidated
  after completion; the ME flushes its whole D-cache before and after a job;
* one job in flight; `image_async_begin()` returns NULL when the ME is busy or
  cannot take the image -> the caller decodes on the CPU;
* a job that does not finish within 12 s (+6 s/Mpx) is fatal (`FATAL: ME: job timed out ...`), as is a job
  that reports failure;
* start-up: PPSSPP/emulator is not special-cased; `meLibDefaultInit()` failure (OFW, read-only `kcall.prx`
  location, unknown ME table) or an ME worker that does not answer is fatal (`nh_fatal`).
  A job that cannot get its buffers is **not** fatal: `me_job_begin()` returns NULL with
  `me_begin_oom_text()` set, `image_last_error()` reads "ME out of memory: ...", and the load fails with no CPU
  fallback. See `OOM-RECOVERY.md`.

## Where it is used

* `nh.c` thumbnail pipeline: the finished download goes to the ME if it is
  idle, the next finished one is decoded by the CPU meanwhile
  (`THUMB PIPE ... decode on Media Engine` / `by=ME|CPU` in `diag.log`).
* `image_load_memory()` (reader pages etc.): uses the ME while the measured
  ME speed is not worse than 1.25x the CPU speed (ms per megapixel, running
  estimates; every 8th decode runs on the CPU to keep its estimate fresh) and
  the calling thread sleeps instead of burning CPU.

## Shared tables and the D-cache (why the first full-quality decode used to hang)

The VP8 tables and the Lanczos kernel LUT are built once on the main CPU (`mecodec_prepare()`), then only
*read* by the ME. The main CPU's D-cache is write-back and the ME reads RAM, so `me_start()` now calls
`sceKernelDcacheWritebackInvalidateAll()` after preparing them. Before that, the ME could see an empty
table and `g_lut_ready == 0` and would build the LUT itself (2050 `sinf()` calls and global writes on a core
that must not do either), which only the Lanczos (`opt=0`) path needs; the box path of `opt=1` never touches
it. `mecodec_run()` refuses to start unless `mecodec_tables_ready()`, and the ME never builds the LUT.

Every job records a progress `stage` in the (uncached) mailbox, printed in the `FATAL:` line: 1 decoding
(incl. loop filter), 2/3/4 scaling Y/U/V (JPEG: 20+plane), 5 colour convert, 6 finished.

## sceJpeg and the 0x80650020 failures

`sceJpegDecodeMJpeg` uses the *firmware's* ME code, not the custom core, and it
fails data-dependently on some thumbnails. The cause cannot be found from the
log alone (the files were not in the bundle). The new log line
`JPEG structure: ... SOF=.. sampling=.. restart=.. APPn=..` prints what is
special about the rejected files, and the image is now decoded by libjpeg
instead of being dropped. **Once the custom core is running, sceJpeg is no
longer used at all** (the core resets the ME; the firmware codec would not
work), so JPEG goes through `jpegfast` on the ME instead.

## Build

    make                 # builds third_party/me-core-install first (cmake + xxd + pspdev)
    make ME_DECODE=0     # no ME code at all (stubs)

CI builds with the ME and fails if that build fails; there is no CPU-only fallback build.
`kcall.prx` is written next to the EBOOT at first use (as in the library's
README); under PSPLink (`host0:`) that may fail -> ME disabled, logged.

## Not verified (no PSP, no toolchain here)

Everything runs on a PC (`sh tests/run_all.sh`: codecs vs libwebp/libjpeg,
fuzzing, ME job under a private arena, and a simulated ME - a thread - speaking
the same mailbox protocol incl. hang/timeout/slow-ME cases). Not testable
here: the `meLibOnProcess` worker on real hardware, cache behaviour, the
ME's actual speed, the CMake/PRX build, suspend/resume (a resumed ME that
stops answering is handled by the timeout, i.e. ME off until restart).
Assumptions to check on device: the ME executes the Allegrex instructions gcc
emits for this code (`clz` was removed from the hot path to be safe), JPEG
restart markers (`DRI`) are implemented but no test file with them could be
produced here. Look for `ME: worker running` and `ME job ok in ...ms
(.. ms/Mpx, cpu est .. ms/Mpx)` in `diag.log`; if the ME turns out slower than
the CPU, the policy above stops using it for synchronous decodes and keeps it
only for the parallel thumbnail slot.

## JPEG chroma upsampling (`mecodec.c`, `run_jpeg`)

A 4:2:0 / 4:2:2 JPEG decoded at 1:1 used to send both chroma planes through the general Lanczos scaler, which
cost more than the decode itself (a 1138x1700 page took ~4.6 s on the ME). When luma needs no resize and a chroma
plane is exactly 2x smaller in width and/or height, `run_jpeg` now upsamples with libjpeg's 3:1 triangle filter,
row by row straight into the RGB conversion (8 x output-width bytes of row buffers; no full-size chroma planes).
`mecodec_arena_bytes` mirrors this condition, so the arena shrinks accordingly. Host check against libjpeg-turbo:
4:2:2 bit-exact, 4:2:0 within 2 levels (the Lanczos path was off by up to 48 at colour edges); host decode time
for the 4:2:0 page 66 ms -> 31 ms. Downscaled outputs, other ratios and 4:4:4/grayscale are unchanged.
