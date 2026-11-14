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
  Reusing one connection or session per host would be the next large speed-up.

## How to check it worked

In `diag.log`, per request: `HTTP timing ... tls_done - tcp_connect_done` should fall from ~560-660 ms to well under
that. Routing decisions are logged as `ROUTE ...` and `FETCH ... routes_tried=N`; `HTTP try ... trust=core|full` shows
which store was used. A `FETCH core CA store did not anchor the chain` line means the core set missed a root: add it to
`WANTED` in `tools/make_ca_core.py`.
