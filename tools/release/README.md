# NHPSP

A nhentai client for the PSP. All image decoding for lossy WebP and baseline JPEG runs on the Media Engine.

Copy this folder to `ms0:/PSP/GAME/` on the Memory Stick and run it from the XMB. The app writes its settings,
favorites, cache and log (`nhpsp.log`) next to `EBOOT.PBP`, and writes `kcall.prx` there on first run, so the
folder must be writable. Logging is off by default in this build; turn it on in Settings.

Menu: X open, Triangle back, L/R change page, Square toggle favorite. Reader: L/R previous/next page, Cross load
full size, hold Square with Up/Down to zoom, D-pad or analog to pan, Triangle back.

See `THIRD_PARTY_NOTICES.md` and `LICENSE`.
