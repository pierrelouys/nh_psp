# Direct WebP diagnostic build

This build keeps the normal NHPSP application and reader intact, but runs one diagnostic immediately after HTTP/TLS initialization:

`https://i1.nhentai.net/galleries/4218837/1.webp`

The diagnostic performs exactly one fetch of that URL, logs the curl/HTTP result and response bytes, passes the returned bytes directly to the normal `image_load_memory()` decoder, logs the decoder stage and error, and displays the decoded pixels with the normal PSP framebuffer routines.

Logs are written to:

- `errors.log` (in the app folder)
- `cache/curl-trace.log` (in the app folder)

After pressing Triangle on the diagnostic screen, the normal app continues normally. Nothing from the normal gallery/navigation features has been removed.

## Build normal app instead

The diagnostic is enabled by default for this diagnostic ZIP. To restore the normal startup without removing any code:

`make DIRECT_WEBP_DIAGNOSTIC=0`
