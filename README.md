# NHPSP

Standalone PSP manga reader using nHentai API, native PSP networking, WebP VP8 decoding, and intraFont.

## Current image behavior

For every page the app reads the concrete filename/path supplied by the gallery API and extracts its extension. That extension is used only to construct the corresponding thumbnail/full-size URL; no image format is guessed or probed. Once bytes arrive, the image decoder is selected from the actual file signature, not from the URL extension.

The reader initially displays the page thumbnail. Press **Square** to request the full-size page. When the full-size image is successfully decoded and is larger than the thumbnail, it immediately replaces the thumbnail and enters **100% zoom**.

**L** previous page, **R** next page, **X** zoom in, **Circle** zoom out, **Square** load full-size, **Triangle** back.

## Build

The GitHub Actions workflow installs PSPDEV dependencies and builds the EBOOT. The workflow artifact contains only `EBOOT.PBP`.
