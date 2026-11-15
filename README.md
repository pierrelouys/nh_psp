# NHPSP

Standalone PSP manga reader using nHentai API, native PSP networking, WebP VP8 decoding, and an embedded Naga10 bitmap font.

## Navigation

At startup the app shows a menu with Popular galleries, Latest galleries, Search, Favorites, Settings, and Exit (Triangle never exits from this menu). Gallery lists display 4 items per page. L/R changes pages, X opens the selected gallery, and Square toggles the selected gallery as a favorite (saved locally as `favorites.txt` next to the app, nothing online). Triangle returns to the startup menu.

The latest-galleries endpoint is `https://nhentai.net/api/v2/galleries?page=%d&per_page=%d`; the popular browser uses the existing popular endpoint with the same pagination parameters.

Popular galleries is a fixed list from a parameterless endpoint; the first 4 are shown, with no paging.

## Network fallback and settings

Each request picks its destination in this order: the last IP that completed a verified request (learned, `netstate.txt`), the pinned IP from settings, fresh IPs from DNS-over-HTTPS (only if those are unreachable), and finally the PSP's own DNS. TLS always verifies the real hostname, so an IP is only a routing hint. Certificates are checked against a small core CA store first and, if a chain is not anchored there, once more against the full bundle (the host is then remembered). See `docs/NETWORK-RESILIENCE.md`. Settings (`settings.txt` next to the app) can force pinned IPs only (never use the PSP's DNS), edit the three pinned IPs (nhentai.net, i., t.; defaults are the previous hardcoded values), and turn logging on/off. Removing a favorite asks for confirmation.

## Diagnostics

With Logging on, `diag.log` (next to the app, rewritten each run) is a timeline: every line is stamped in ms since launch. It records Wi-Fi state changes, each screen shown, every HTTP attempt (DNS / TCP / TLS / first-byte / transfer times, chunk gaps, signal, errors), fallback decisions, JSON parse times, thumbnail download vs decode, image decode time and heap. `errors.log` is unchanged.

## Current image behavior

For every page the app reads the image type from the gallery API: `images.pages[].t` when present, or the extension of `pages[].path` in responses that expose the page list at the top level. The requested extension is tried first. If that request fails, the app falls back to JPG and then WebP. Fallbacks are intentionally retained.

The reader initially displays the page thumbnail, automatically scaled to fit the active screen orientation. Press **Cross** to request the full-size page. When the full-size image is successfully decoded and is larger than the thumbnail, it replaces the thumbnail and is also fitted to the screen. The displayed percentage is relative to the source image: **100%** means native 1:1 pixels, while the fit percentage varies with the image dimensions and Tate mode.

**L/R** previous/next page, **Cross** load full-size, hold **Square** with **UP/DOWN** to zoom (use LEFT/RIGHT in Tate mode), D-pad/analog to pan, **Triangle** back.

## WebP decoding speed

Lossy WebP is decoded by `src/vp8fast.c` (PSP-tuned, bit-exact with libwebp) straight to YUV and resized as planes; tiny-webp is the fallback. See `docs/WEBP-SPEED.md`.

## Media Engine decoding

Optional (custom firmware): WebP and JPEG can be decoded on the Media Engine while the CPU decodes another image. See `docs/ME-DECODE.md`.

## Build

`make` builds `EBOOT.PBP` (needs PSPDEV). The GitHub Actions workflow does the same and packages the Memory Stick layout.

## Development with PSPLink

`tools/psplink/run.sh` builds the app as a PSPLink PRX, launches it over USB and follows `errors.log` on the PC. See [docs/psplink.md](docs/psplink.md).

## Layout

- `src/`, `third_party/`, `Makefile` - the app.
- `tools/` - development tooling that is not part of the app (PSPLink workflow, WSL2 USB helpers).
- `docs/` - notes, test plan and PSPLink guide.
