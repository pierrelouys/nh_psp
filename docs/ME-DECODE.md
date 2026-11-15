# Media Engine decoding

Goal: while the main CPU decodes (or runs TLS for) one image, the Media Engine
decodes another. Built on `third_party/psp-media-engine-custom-core`
(vendored, MIT) - **custom firmware only**; everywhere else the app silently
uses the CPU decoders exactly as before.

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
* a job that does not finish within 12 s (+6 s/Mpx) marks the ME dead for the
  session (its buffers are leaked on purpose, it may still write to them) and
  the image is decoded on the CPU;
* start-up: PPSSPP/emulator is detected and skipped; `meLibDefaultInit()`
  failure (OFW, read-only `kcall.prx` location, unknown ME table) is logged and
  the CPU path is used.

## Where it is used

* `nh.c` thumbnail pipeline: the finished download goes to the ME if it is
  idle, the next finished one is decoded by the CPU meanwhile
  (`THUMB PIPE ... decode on Media Engine` / `by=ME|CPU` in `diag.log`).
* `image_load_memory()` (reader pages etc.): uses the ME while the measured
  ME speed is not worse than 1.25x the CPU speed (ms per megapixel, running
  estimates; every 8th decode runs on the CPU to keep its estimate fresh) and
  the calling thread sleeps instead of burning CPU.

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

CI tries the ME build and falls back to `ME_DECODE=0` with a warning.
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
