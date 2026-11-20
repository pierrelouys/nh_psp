# Network resilience: certificates and IPs

Goal: keep working when nhentai's certificates, CA, or IPs change, and when DNS is blocked, without making any
request slower. Verification is never disabled.

## What the logs showed (psplink run, Italy, 2026-11-14)

| Observation | Evidence |
| --- | --- |
| System DNS returns a block-page server | `nhentai.net` -> `85.18.95.160`, cert `CN=85.18.95.160`, FastWeb, expired 2026-02-25 (`BADCERT_EXPIRED`) |
| That attempt wasted 7.7 s, once per session | `tcp_connect_done=5734ms`, then `FETCH system-dns attempt failed after 7725ms` |
| Pinned IPs connect in 30-60 ms | `tcp_connect_done=33..59ms` on every pinned request |
| TLS has a ~0.57 s floor on every request | `tls_done - tcp_connect_done` = 560-660 ms on all repeat connections to a host |
| First contact per host adds ~1.1 s of key exchange | `tls_done` 1.7-1.9 s on the first request per host |
| The floor is not crypto | `cache/curl-last.log` shows `mbedTLS re-using session` (abbreviated handshake) and that request still took 636 ms |

An abbreviated (resumed) handshake does no public-key work, so the constant ~0.57 s is almost certainly libcurl
re-reading and re-parsing `cacert.pem` (152 certs, 227 KB) on every new connection. libcurl 7.64 + mbedTLS has no
parsed-CA cache. Confirm on device: compare `tls_done - tcp_connect_done` before and after this change.

## Design

### IP selection (`src/route.c`)

The IP is only a routing hint: TLS verifies the hostname, so a wrong IP can fail but cannot mislead. Candidates, best first:

1. **Learned IP**: last IP that completed a verified request (`netstate.txt`). Zero lookup cost.
2. **Pinned IP** from Settings (defaults unchanged).
3. **DNS-over-HTTPS** (`1.1.1.1`, then `8.8.8.8`, over HTTPS to the IP, so no DNS needed): only when 1 and 2 are
   unreachable. Main thread only; the answer is cached for the session.
4. **PSP system DNS**: last resort (and skipped when "Always use fallback IPs" is ON).

Before the first request to a host in a session, a candidate gets a TCP-connect probe (about one RTT, ~40 ms) with a
2.5 s limit, so a dead or black-holed IP costs 2.5 s instead of the 15 s connect timeout. After one verified request
the host is trusted for the session and probing stops. A verified success writes the IP back to `netstate.txt`, so
the next launch starts from what worked, including IPs learned through system DNS in unblocked countries.

### Trust store

- Every connection loads the **core store** (`src/ca_core.c`, 13 roots, ~18 KB): ISRG X1/X2 (Let's Encrypt), GTS R1/R4,
  GlobalSign Root CA, USERTrust RSA/ECC, SSL.com (4), DigiCert G2/G3. These cover Let's Encrypt, Google Trust
  Services, SSL.com, Sectigo and DigiCert, the CAs Cloudflare and the image hosts use, and the DoH endpoints.
- If a chain fails as untrusted (not expired, not a name mismatch), that request is retried once against the **full
  bundle** (`cacert.pem`, 152 roots), and the host is remembered in `netstate.txt` as needing the full store. Worst
  case is today's speed, plus one failed attempt, once.
- Leaf and intermediate rotation never matter: only roots are trusted. A leaf expiring (the current `*.nhentai.net`
  leaf expires 2026-12-11) is just a new leaf from the same root.
- To refresh trust without rebuilding, put a current `cacert.pem` next to the app as `cacert_user.pem`; it replaces the
  embedded full bundle on the fallback path.
- Regenerate the core store with `python3 tools/make_ca_core.py [fresh-cacert.pem]` (needs `openssl`).

### Why this is not slower

| Path | Before | After |
| --- | --- | --- |
| Normal request (any country) | CA bundle parse ~0.5 s + handshake | ~13-cert parse, so roughly 0.5 s less per connection, for every request and every parallel worker |
| First request per host | n/a | +~40 ms TCP probe, once per session |
| Blocked-DNS country, session start | +7.7 s on the first request, every session | 0 (learned/pinned IP first) |
| Stale IP | app broken | 2.5 s probe + ~1.5-2 s DoH, once, then cached |
| CA outside core | n/a | one failed attempt + today's speed, once, then remembered |

## What it does not fix

- IP-level or SNI-level blocking of nhentai's own addresses: no DNS trick helps.
- A wrong PSP clock: certificate dates are checked against the RTC (`timefix.c`), so a clock reset to 2005 fails every
  handshake. Not addressed here.
- Per-request TLS cost beyond the CA parse: each request is still a fresh connection (`FRESH_CONNECT`/`FORBID_REUSE`),
  and parallel thumbnail workers each do a full ~1.1 s key exchange because they do not share a session cache.
  Reusing one connection or session per host would be the next large speed-up. (Session sharing is now done, see below.)

## Shared TLS sessions and warm-up

Log of 2026-11-20: the first list opened 4 thumbnail workers at once; each did its own full handshake (~1.3 s of
main-CPU key exchange, so they cannot overlap) and the batch took 13 s for 135 KB. Parallel connections stay (a
single connection can be window-limited to a few KB/s, and decoding can start as soon as one image lands), so the
fix is to make extra connections cheap rather than to have fewer:

- `src/http.c` creates one `CURLSH` that shares **only** the TLS session cache (`CURL_LOCK_DATA_SSL_SESSION`) and
  attaches it to `g_curl`, every worker handle and the warm-up handle (again after each `curl_easy_reset`). The first
  full handshake with a host stores a session; every other handle then does a resumed handshake with no public-key
  work. Connections and DNS are not shared, so each handle still owns its sockets. The lock callbacks use a PSP
  semaphore and are recursive per thread.
- `http_warmup_start()` (called from `main()` after `http_init()`) probes the three routes on the main thread, then
  starts a low-priority thread that completes one TLS handshake with `nhentai.net`, `t.nhentai.net` and
  `i.nhentai.net`, in that order. It runs during the "Connected" splash (still 1.2 s; `main()` now stamps the time in
  `connect_wifi()` and sleeps whatever is left after init) and while the menu sits idle. A completed, verified
  handshake teaches the route cache like any verified request.
- The handshake uses `CURLOPT_CONNECT_ONLY` on a temporary handle (`warm_handshake()` in `http.c`): no request is
  sent, so the server's answer for `/` cannot fail it, and the socket is closed at once. TLS options match
  `parallel_get_once()` because the session-cache lookup matches on them.
- `http_warmup_stop()` waits for the thread (HOME exit cancels its transfer first); net reset and shutdown call it.
- `http_warmup_reap()` deletes the thread as soon as it has ended (checked at the start of every
  `http_get_to_memory()` and before the thumbnail workers launch). A returned thread keeps its 32 KB stack until it is
  deleted, and the SDK leaves only 512 KB of user partition outside the malloc heap, so a lingering warm-up thread is
  the suspected reason the 4th thumbnail worker failed with `0x80020190` (NO_MEMORY) in every batch of the 2026-11-20
  run. `PART ...` log lines (`nh_diag_part()`: total and largest free block in the user partition) are written at
  warm-up start, after the reap, at worker launch and on a worker create failure, to confirm or refute that.
- Thumbnail workers use 16 KB stacks (`NH_THUMB_STACK` in `nh.c`); the last run logged ~6.5 KB used per worker.
- Log: `WARM host=... via=<ip> <verdict> curl=N tls=Xms wall=Yms [err=...]` once per host. The verdict is computed
  from the result (`handshake ok, session cached` only when curl=0); the old line printed that claim regardless.

### Fix of 2026-11-20 (second log)

`i.nhentai.net` was never warmed: the warm-up logged `curl=6 wall=2542ms`, and the first page then paid a full
1310 ms handshake. 2542 ms is the 2.5 s probe window plus one RTT. The warm-up thread re-ran the TCP probe on its own
(`route_iter_next` probes until a verified request has succeeded, and the main thread's probe result was not
remembered), and with the other hosts' traffic running, a probe that missed its window sent the thread to the
PSP's DNS, which fails in a thread (curl=6). This is the best fit to the numbers; the in-thread probe is silent, so
the log could not show it directly. Changes:

- `route.c` remembers the IP the main thread probed (`g_probed`) and skips the probe for that IP in workers and the
  warm-up thread. A failed attempt clears it, and so does `route_reset_session()`. Thumbnail workers lose the same
  redundant probe on the first batch.
- The warm-up thread never uses the PSP's DNS; it skips the host instead (`curl=-2`).
- The log now shows which IP was used and the TLS time.

Not verified on a device. Check the next log: `WARM host=i.nhentai.net ... handshake ok` with `tls=` about 1300 ms,
and the first `i.` page fetch showing `tls_done` near 150 ms instead of 1310 ms.

Open questions the next log answers: do these servers resume sessions at all (compare `tls_done` on the first list
fetch, the first thumbnail batch and the first page open with the 1.3 s full-handshake figure), and how long do
sessions live (a long idle menu may bring the full handshake back).


## How to check it worked

In `diag.log`, per request: `HTTP timing ... tls_done - tcp_connect_done` should fall from ~560-660 ms to well under
that. Routing decisions are logged as `ROUTE ...` and `FETCH ... routes_tried=N`; `HTTP try ... trust=core|full` shows
which store was used. A `FETCH core CA store did not anchor the chain` line means the core set missed a root: add it to
`WANTED` in `tools/make_ca_core.py`.
