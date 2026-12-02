# NHPSP

A nhentai client for the PSP. Browse popular and latest galleries, search, keep favorites and read, all on the console.

It is more than a gag because of how it handles images. All the decoding of lossy WebP and baseline JPEG runs on the PSP's **Media Engine**, the second core in the PSP that normally sits idle, courtesy of mcid's [Media Engine custom core](third_party/psp-media-engine-custom-core). The main CPU is free for the network and the UI while the ME decodes, resizes and colour-converts a page straight to its final pixels. Full-size pages load on a PSP-1000 without taking forever or running out of memory, and loading a page of thumbnails went from about 15 seconds in an early build to 2 to 3 seconds on average now (the author's own timings).

It runs on a real PSP-1000.

## Image decoding

| Format | Where | Decoder |
|---|---|---|
| Lossy WebP (no alpha) | Media Engine | `src/vp8fast.c` |
| Baseline JPEG | Media Engine | `src/jpegfast.c`, with reduced-size decoding for thumbnails |
| Progressive JPEG, PNG, GIF, lossless, alpha and animated WebP | Main CPU | libjpeg, libpng, giflib, tiny-webp |

- **WebP.** I never saw a PSP app decode WebP before, so Claude wrote one. `vp8fast.c` is a VP8 key-frame decoder that follows RFC 6386 and is structured after libwebp so it behaves on the PSP's small data cache. It was checked against libwebp's output. [tiny-webp](https://github.com/justus2510/tiny-webp) is the fallback for files it declines. See `docs/CHANGELOG.md`.
- **Routing.** One job runs on the ME at a time. While it decodes one image, the CPU can decode another. Reader pages go to the ME while it is not measurably slower than the CPU. See `docs/CHANGELOG.md`.
- **No fallback for the ME.** If the ME cannot start or a job fails, the app logs a fatal error and stops on purpose instead of limping on. The custom core needs custom firmware, and it writes `kcall.prx` next to the EBOOT on first use.

## Using it

The start menu has Popular, Latest, Search, Favorites, Settings and Exit. Galleries are listed four to a page.

| Where | Buttons |
|---|---|
| Lists | L/R page, Cross open, Square toggle favorite, Triangle back |
| Reader | L/R previous/next page, Cross load the full-size page, hold Square with Up/Down to zoom (Left/Right in Tate mode), D-pad or analog to pan, Triangle back |

![The Latest list: four galleries on page 3, each with a thumbnail, title and ID, and the button hints along the bottom](docs/img/20261202043320.png)

*The Latest list. Four galleries per page, each with its cover thumbnail, title and ID, a "PAGE 3" marker and a memory readout (MEM, in MiB) at the top right. The bottom line shows the buttons: Cross open, L/R page, Square favorite, Triangle back. The bottom-left entry is still showing a blank white thumbnail.*

The reader shows the page thumbnail first, fitted to the screen. Cross requests the full-size page, which replaces the thumbnail once decoded. Favorites are saved locally in `favorites.txt`. Search input is a Danzeff-style keyboard by default, or the Sony on-screen keyboard if you pick it in Settings. Settings also has Tate mode, thumbnail loading, scroll speed, logging and the network options.

![Loading a full-size page: "Page 2/91 (full size)", a progress bar at 223 KB of 315 KB, 118 KB/s and Wi-Fi 95%](docs/img/20261202043531.png)

*Loading a full-size page. The title is at the top and "Loading full image..." under it. The bottom shows the page (2/91, full size), a progress bar, the speed (118 KB/s), the amount received (223 KB of 315 KB), the time elapsed (1 s), the Wi-Fi signal (95%) and Triangle to cancel.*

![The reader showing page 2/91 at full size, zoomed to 43%](docs/img/20261202043543.png)

*The same page once decoded and shown in the reader. The top left reads "2/91 FULL" and "43%" (the zoom level), and the memory readout is at the top right.*

## Network

Requests use libcurl with mbed TLS. For each request the app tries the last IP that completed a verified request, then the pinned IP from Settings, then fresh IPs from DNS-over-HTTPS, and last the PSP's own DNS. TLS always verifies the real hostname, so an IP is only a routing hint. Settings can force pinned IPs only. See `docs/CHANGELOG.md`.

## Files next to the app

`settings.txt`, `favorites.txt`, `netstate.txt`, `cache/`, the CA store files and `kcall.prx` are written next to `EBOOT.PBP`. With logging on, `nhpsp.log` there is a timeline in milliseconds since launch: Wi-Fi state, screens, every request with its timings, thumbnail download and decode, and heap.

## Building

Needs the [pspdev](https://pspdev.github.io/) toolchain, `cmake` and `xxd` for the Media Engine library, and `curl` the first time, to fetch `tiny_webp.h`.

```sh
bash build.sh            # EBOOT.PBP in the repo root
bash build.sh release    # EBOOT.PBP with logging off by default, packaged as NH_PSP_YYYYMMDD/
bash build.sh all        # logging on, packaged, then the PSPLink PRX staged and run
bash build.sh psplink    # stage the PSPLink folder without launching
bash build.sh clean
```

The release folder is flat: `EBOOT.PBP`, a README, `LICENSE` and `THIRD_PARTY_NOTICES.md`. Copy it to `ms0:/PSP/GAME/`. Release only changes the logging default for a fresh `settings.txt`; an existing one keeps its value. The app has no data folder to ship, since the CA bundle and font are compiled in.

The PRX is for PSPLink only. It is linked from the same objects as the EBOOT, so nothing is compiled twice, and staged as `nhpsp.prx` and `nhpsp.elf` in `NH_PSP_PSPLINK_YYYYMMDD/` at the repo root, never in the release. See `docs/psplink.md`. The Makefile can also be run directly (`make`, `make PSPLINK=1`).

## Layout

`src/` the app, `third_party/` the Media Engine core, `tools/` PSPLink scripts and the release files, `docs/` the changelog and the PSPLink guide.

## Credits

The Media Engine custom core is by mcid (m-c/d). The fallback WebP decoder is [justus2510/tiny-webp](https://github.com/justus2510/tiny-webp). The search keyboard adapts [Danzeff](https://github.com/PSP-Archive/Danzeff) by Dave Leaver ("danzel"), and the font tables come from GBFileSelecter004 ([mobilehackerz.jp](https://mobilehackerz.jp/contents/Software/PSP/Others)). See `LICENSE` and `tools/release/THIRD_PARTY_NOTICES.md`.
