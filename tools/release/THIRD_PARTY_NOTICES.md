# Third-party notices

## Media Engine custom core
By mcid (m-c/d), MIT (text in `LICENSE`). Vendored in `third_party/psp-media-engine-custom-core/`. It runs the
image decoders on the PSP's Media Engine.

## tiny-webp
`tiny_webp.h` from justus2510/tiny-webp (https://github.com/justus2510/tiny-webp), used as the fallback WebP
decoder for files the app's own decoder declines. It is fetched at build time and is not stored in the repo.
Its licence is not recorded here.

## Danzeff keyboard
The optional search keyboard adapts the character map and controller behaviour from Danzeff by Dave Leaver
("danzel"), archived at https://github.com/PSP-Archive/Danzeff. Its display is rewritten to use the app's font; none of the original
keyboard images are used. Its licence is not recorded here.

## Font
The embedded Naga10 bitmap font tables and Unicode map come from GBFileSelecter004, from
https://mobilehackerz.jp/contents/Software/PSP/Others.
Its licence is not recorded here.

## VP8 decoder
`vp8fast.c` is an independent implementation of the VP8 key-frame decoding process (RFC 6386), structured after
libwebp and checked against libwebp's output. It contains no libwebp code.

## Libraries linked from the pspdev toolchain
libcurl, mbed TLS, libjpeg, libpng, giflib and zlib. Their licences are those of the pspdev packages.
