# NHPSP

Standalone PSP manga reader using nHentai API, native PSP networking, WebP VP8 decoding, and intraFont.

## Current image behavior

The home screen requests `https://nhentai.net/api/v2/galleries?page=%d&per_page=%d` and displays 4 galleries per page. Thumbnail filenames come from the API's `thumbnail` field and are requested using the exact API-supplied path/extension.

For a gallery opened in the reader, page image extensions come from the API's individual `pages[].path` filenames. The full-size request uses that exact extension; no image-format guessing is used when the API provides it.

The reader initially displays the page thumbnail. Press **Square** to request the full-size page. When the full-size image is successfully decoded and is larger than the thumbnail, it immediately replaces the thumbnail and enters **100% zoom**.

**L** previous page, **R** next page, **X** zoom in, **Circle** zoom out, **Square** load full-size, **Triangle** back.

## Build

The GitHub Actions workflow installs PSPDEV dependencies and builds the EBOOT.
