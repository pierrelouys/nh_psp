# Out-of-memory recovery for page images

There is no pixel-count limit on decoded images. Only format sanity bounds remain: width and height >= 1,
<= 16383 for WebP, <= 65535 for JPEG and PNG. A page of any size is attempted; running out of RAM is a
recoverable error, never a rejection and never a CPU fallback for an image the Media Engine can decode.

## Where an out-of-memory error comes from
* ME job buffers (`me_job_begin`): returns NULL, `me_begin_oom_text()` = "ME out of memory: job buffers (arena N + output M bytes)".
  `image_async_begin()` copies that into `image_last_error()`; `image_try_me_sync()` returns -1, so the load fails
  instead of decoding on the CPU.
* CPU-only formats (PNG, progressive JPEG, lossless/alpha WebP): their existing "... allocation failed" errors.
* `reader.c` recognises all of these in `text_error_is_oom()`.

## Reader ladder (`load_decoded_page_full`)
The compressed bytes stay in RAM for every step, so nothing is redownloaded.
1. Evict cached pages (LRU), then release the active preview, retrying at full size after each.
2. Only when nothing is left to evict: retry the same decoder with a smaller output, linear size
   70%, 50%, 35%, 25%, 18%, 12.5% (1/8) of the source (`image_load_memory_scaled`).
3. If even 1/8 fails, the normal "could not be loaded" retry prompt appears.

The page then displays at the reduced size; the overlay and zoom percentage follow the decoded size
(100% = decoded pixels). Log stage `full-decode-oom-downscale` marks each reduced attempt.

## Related fix
CPU libjpeg path: the DCT scale loop used to pick 1/2 scale even at full size. It now starts at 1/1 and only
steps down when a target size (max_w/max_h) asks for it.
