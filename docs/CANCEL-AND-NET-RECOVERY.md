# Triangle to cancel, and recovery from a dead network stack

## Triangle = cancel (any loading screen)

`ui_message()` starts every loading screen and calls `http_cancel_reset()` (clears the flag, drains stale
button presses from the controller latch). While a request runs:

- main-thread transfers: libcurl's progress callback (`xferinfo_cb`) calls `http_cancel_poll()`;
  a Triangle press makes it return non-zero, which aborts the transfer (`CURLE_ABORTED_BY_CALLBACK`).
- thumbnail batches: the main thread polls in its wait loop and latches the flag; worker threads only read the
  flag from their own progress callback (workers never touch the pad or the screen).
- route probe / DNS-over-HTTPS / Wi-Fi reconnect also stop.

The flag stays set until the next `ui_message()`, so the rest of a batch (other thumbnails, remaining routes)
fails instantly instead of each waiting out its own timeout. `net_request_failure_choice()` returns 0 ("Back")
for a cancel without showing the failure menu. Choosing Retry or Reconnect in that menu clears the flag.

The panel shows `△ CANCEL` (`CANCELLING...` once pressed). Decoding an already downloaded image is CPU-bound
and cannot be cancelled; the press is remembered and cancels the next request of that screen.

## Network stops loading after a few minutes (psplink/diag.log, 2026-11-14)

Observed: ~40 healthy requests (TCP connect 30-60 ms), then from t=300 s every request, to every host, never
completes the TCP handshake (`tcp_connect_done=0ms`, 15 s timeout), including DoH to 1.1.1.1 / 8.8.8.8.
Heap was fine (`live` bytes tiny). "Reconnect Wi-Fi" got a new association and IP (state 4) and nothing changed.

"Reconnect Wi-Fi" only cycled Apctl (the access-point association). The PSP inet stack (`sceNet*` / `sceNetInet*`
socket state and pool) was never reset, so whatever was wedged there survived.

Change: `net_reconnect_last_profile()` now calls `net_full_reset()` first (Apctl disconnect,
`pspSdkInetTerm()`, 0.5 s, `pspSdkInetInit()`, forget per-session route verdicts), then joins the profile.

This is a hypothesis fitted to the log, not a proven root cause. New diagnostics settle it on the next run:

- `NETDIAG connect black-hole #N in a row; last main-thread success Xs ago` and
  `NETSTATE at black-hole: apctl_state=.. ip=.. gateway=..` on every request that never reached TCP connect.
- `NETRESET begin/done` around the reset, with a `NETSTATE before reset` line.

How to read the result: requests succeed again after `NETRESET done` => stack-level wedge, fixed by the reset
(next step is finding what leaks it). Still black-holed after `NETRESET done` with a sane `ip`/`gateway` =>
the problem is outside the PSP (router/NAT/ISP), and the reset cannot help.
