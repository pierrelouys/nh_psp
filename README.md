# NHPSP

Standalone PSP manga reader using nHentai API, native PSP networking, WebP VP8 decoding, and intraFont.

## Current image behavior

For every page the app reads the image type from the gallery API: `images.pages[].t` when present, or the extension of `pages[].path` in responses that expose the page list at the top level. The requested extension is tried first. If that request fails, the app falls back to JPG and then WebP. Fallbacks are intentionally retained.

The reader initially displays the page thumbnail. Press **Square** to request the full-size page. When the full-size image is successfully decoded and is larger than the thumbnail, it immediately replaces the thumbnail and enters **100% zoom**.

**L** previous page, **R** next page, **X** zoom in, **Circle** zoom out, **Square** load full-size, **Triangle** back.

## Build

The GitHub Actions workflow installs PSPDEV dependencies and builds the EBOOT.
