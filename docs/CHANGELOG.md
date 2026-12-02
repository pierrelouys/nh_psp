# Changelog

Condensed from the project's old working notes. Newest areas first within each section. Timings were read from
PSPLink logs on a PSP-1000 at 222/111 MHz unless noted; items marked "not verified" were never confirmed on the device.

## Media Engine

- **ME is mandatory.** There is no CPU-only build and no `ME_DECODE=0` option. The simulated-ME and stub paths,
  and the firmware `sceJpeg` decoder path (which only ran when the ME was off and failed with `0x80650020` on some
  thumbnails), were removed. Any ME failure (init, a job that fails or hangs, no answer from the worker) is logged
  as `FATAL:` and stops the app on purpose. A job that cannot get its buffers is not fatal: the load fails with an
  "ME out of memory" error.
- **What runs on the ME:** lossy WebP without alpha (`vp8fast.c`) and baseline JPEG (`jpegfast.c`, with 1/2, 1/4 and
  1/8 reduced-size IDCT for thumbnails). Each job parses, decodes, resizes and colour-converts straight to final
  pixels. PNG, GIF, progressive JPEG, lossless, alpha and animated WebP stay on the CPU, which is routing and not
  recovery.
- **ME-safe code:** no `malloc` (a per-job arena), no writes to globals (the two cores' caches are not coherent),
  integer maths apart from the Lanczos weight set-up.
- **Protocol (`me_host.c`):** a mailbox and job descriptor accessed only through the uncached alias. Job buffers are
  64-byte aligned with a spare cache line on each side. One job is in flight at a time. A job that takes longer
  than 12 s (+6 s per megapixel) is fatal.
- **Routing:** thumbnails go to the ME when it is idle, while the CPU decodes the next finished download. Reader
  pages use the ME while its measured speed (ms per megapixel) is not worse than 1.25x the CPU's. Every 8th decode
  runs on the CPU to keep that estimate fresh.
- **Hang fix:** the VP8 tables and Lanczos LUT are built on the main CPU and only read by the ME. `me_start()` now
  writes back the whole D-cache after preparing them. Before that, the ME could see empty tables on the first
  full-quality decode and hang. Every job records a progress `stage` in the mailbox, printed in the `FATAL:` line.
- **JPEG chroma:** a 4:2:0 or 4:2:2 JPEG at 1:1 used to send both chroma planes through the Lanczos scaler (a
  1138x1700 page took about 4.6 s on the ME). It is now upsampled with libjpeg's triangle filter straight into the
  colour conversion, with no full-size chroma planes. Checked on a PC against libjpeg-turbo (4:2:2 bit-exact, 4:2:0
  within 2 levels). The device speed-up was not measured.

## WebP and image pipeline

- **`vp8fast.c`:** own VP8 key-frame decoder (RFC 6386), structured after libwebp for the PSP's 16 KB data cache:
  a 1 KB work buffer, one macroblock row decoded and then filtered, no divisions, no 64-bit maths. It was checked
  against libwebp on a PC and is the primary WebP path. tiny-webp is the fallback for files it declines (alpha,
  animation, lossless, rejected streams). Chroma is replicated, not interpolated, so saturated colour edges differ
  by about 2 levels from libwebp.
- **Output straight from YUV (`imgscale.c`):** when the result is smaller than the source, Y, U and V are resampled
  as 8-bit planes and only the output pixels are converted to RGB. A 2 MP page needs about 3 MB while decoding
  instead of about 8 MB.
- **Loop filter** is skipped for thumbnails and whenever the output is 3x or more smaller than the source.
- **Removed a dead pass:** tiny-webp's RGBA bytes already match the app's pixel word, so the in-place rewrite did
  nothing.
- **CPU Lanczos sink** (PNG, CPU JPEG, alpha WebP): int32 instead of int64, no per-pixel divisions on opaque rows.
  The weight set-up uses single-precision `sinf()`; it took 1286 ms of a 1984 ms PNG preview before. Weights differ
  by at most 2/16384.
- **PNG thumbnails** are requested as `<name>.png.webp` and decoded on the ME. The original PNG is the fallback if
  the download or decode fails.
- **Clock:** there is no clock boost. The 333 MHz request never took effect, because the clock cannot change while
  WLAN is active, so the app stays at 222/111 MHz.
- **Result:** a reader preview resize of about 2.6 s was expected to drop to about 0.1 s by operation count (not
  measured). The author's own timing for a page of thumbnails is about 15 s in an early build against 2 to 3 s now.
- **CPU libjpeg path:** the DCT scale loop picked 1/2 scale even at full size. It now starts at 1/1.
- **WebP full-size allocation:** for WebP images within the 2.4 MP budget, the conversion to PSP pixels is done in
  place, which removes a second full-size buffer.
- **Image formats:** gallery page and thumbnail extensions come from the API's `pages[].path` and are used as given.
  There is no JPG/WebP probing. With no usable extension the request fails and writes a metadata error to
  `errors.log`. Decoder failures are now logged too, since they used to look like download failures.
- **No pixel limit:** only format bounds remain (up to 16383 for WebP, 65535 for JPEG and PNG).
- **Out-of-memory ladder in the reader:** evict cached pages, then release the active preview, and only then retry
  at a smaller output (70%, 50%, 35%, 25%, 18%, 12.5%). The compressed bytes stay in RAM, so nothing is
  re-downloaded. If 1/8 also fails, the usual retry prompt appears.

## Network

- **IP choice (`route.c`):** the last IP that completed a verified request (`netstate.txt`), then the pinned IP from
  Settings, then DNS-over-HTTPS (1.1.1.1, then 8.8.8.8), then the PSP's own DNS. Certificates are always verified
  against the real hostname, so an IP is only a routing hint. Before the first request to a host, a candidate gets
  a TCP probe with a 2.5 s limit, so a dead IP costs 2.5 s instead of the 15 s connect timeout.
- **Why:** on one PSPLink run in Italy, system DNS returned an ISP block-page server with an expired certificate
  and wasted 7.7 s once per session.
- **Trust store:** every connection loads a core store of 13 roots (`ca_core.c`, about 18 KB) instead of the full
  152-root bundle. A chain that fails as untrusted is retried once against the full bundle, and the host is
  remembered. A `cacert_user.pem` next to the app replaces the embedded full bundle. Loading the full bundle on
  every connection was the suspected cause of a constant 0.57 s TLS floor, and the app saves roughly that per new
  connection.
- **Shared TLS sessions:** one `CURLSH` shares only the TLS session cache between all handles, so extra connections
  do a resumed handshake. Before this, four parallel thumbnail workers each paid a full 1.3 s key exchange and a
  batch took 13 s for 135 KB.
- **Warm-up:** a low-priority thread completes one TLS handshake each with `nhentai.net`, `t.nhentai.net` and
  `i.nhentai.net` during the splash and while the menu is idle, using `CURLOPT_CONNECT_ONLY`.
- **Warm-up fix:** `i.nhentai.net` was never warmed because the thread repeated the TCP probe and fell through to
  the PSP's DNS, which fails in a thread. The probed IP is now remembered, and the thread never uses system DNS.
- **Thumbnail workers:** they use 16 KB stacks. A lingering warm-up thread (32 KB stack) is the suspected reason
  the fourth worker failed with `0x80020190` (no memory), so finished warm-up threads are now reaped.
- **Dead network stack:** one run showed about 40 healthy requests, then every connection stalled at the TCP
  handshake from t=300 s, and "Reconnect Wi-Fi" did not help. Reconnect now also resets the PSP's inet stack
  (disconnect, `pspSdkInetTerm`, wait, `pspSdkInetInit`) before rejoining. This is a hypothesis fitted to the log
  and was not proven; `NETDIAG` and `NETRESET` log lines show whether it worked.
- **Not fixed:** IP-level or SNI-level blocking, and a PSP clock reset to 2005, which fails every handshake.
- **Not verified on the device:** the warm-up and shared-session gains, and whether the servers resume sessions at
  all.

## Interface

- **Triangle cancels** any loading screen, including thumbnail batches and Wi-Fi reconnects. The press is remembered
  during an image decode and cancels the next request. A cancel returns to the previous screen without the failure menu.
- **Failed requests** open a menu with Retry, Back and Reconnect Wi-Fi.
- **HOME > Exit Game** works from every screen. Loops that poll input exit cooperatively. Screens that do not poll
  (decode, download, system keyboard) are covered by a watchdog that exits after 3 s, and waits for a running ME job
  (up to 10 s more) so the ME is not writing into memory the system takes back.
- **Reader:** SELECT opens a panel with Tate mode and a scroll-speed slider (1 to 10). Each page starts at the zoom
  that fits it to the screen. Tate mode rotates the scroll axes and recalculates the fit. The memory readout uses the
  newlib heap (`mallinfo()`), not `sceKernelTotalFreeMemSize()`.
- **Thumbnails:** "Load gallery-list thumbnails" is off by default. When on, the detail screen reuses the decoded list
  thumbnail instead of fetching the cover again. The reader's page-1 preview is a separate request.
- **Search:** the Danzeff-style keyboard is the default, with the Sony keyboard as an option. The last 12 queries are
  kept in `search_history.txt`. The Latest, Search and Favorites page badges match the real page number.

## Build and packaging

- `bash build.sh` builds the EBOOT. `release` packages `NH_PSP_YYYYMMDD/` with logging off by default. `all` builds
  with logging on, packages, then runs PSPLink. The PRX is linked from the same objects as the EBOOT and is staged
  in `NH_PSP_PSPLINK_YYYYMMDD/`, never in the release.
- The Media Engine core is built from `third_party/` with cmake and xxd into a private prefix.
- `tiny_webp.h` is fetched on first use, and CI copies it in.
