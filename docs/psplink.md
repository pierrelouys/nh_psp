# Running NHPSP with PSPLink

`tools/psplink/run.sh` builds the app as an unencrypted PRX, serves `dist/psplink/` to the PSP as `host0:/`
through `usbhostfs_pc`, and runs `ldstart host0:/nhpsp.prx` through `pspsh`. No Memory Stick copy, and the
app's logs land on the PC while it runs.

## Prerequisites

- PSPDEV installed (found automatically at `~/pspdev`, `/usr/local/pspdev` or `/opt/pspdev`, or set `PSPDEV`),
.
- PSPLink running on the PSP, connected by USB. `usbhostfs_pc` and `pspsh` come with PSPDEV.
- At least one saved PSP Wi-Fi connection (the app lists them and asks which to use if there are several).
- **WSL2:** usbipd-win on Windows and the PSP Type-B libusb-win32 driver (Zadig), as in the PSPDEV WSL guide.
  The script calls `tools/psplink/attach-psp-wsl.ps1` through `powershell.exe` to bind and attach the PSP;
  expect one UAC prompt the first time.

## Use

```sh
tools/psplink/run.sh                # build, launch, follow errors.log
tools/psplink/run.sh --build-only   # build and stage only
PSPLINK_PORT=10000 JOBS=2 USBHOSTFS_SUDO=0 tools/psplink/run.sh
PSPLINK_RESET=1 tools/psplink/run.sh   # experimental: restart PSPLink first
```

PSPLink does not free memory left behind by other apps, so heap figures depend on what ran before. The reliable
fix is to quit PSPLink to the XMB and start it again before a measurement run. `PSPLINK_RESET=1` automates that
with `pspsh reset`, but `reset` drops the USB device (on WSL2 it must be re-attached through usbipd-win) and
may need `usbhostfs_pc` restarted, so it is off by default. The script always tries to unload a stale `nhpsp`
module from an earlier run.

## Where things go

`dist/psplink/` is `host0:/`:

| File | What |
| --- | --- |
| `nhpsp.prx`, `nhpsp.elf` | build output; the ELF is for symbolizing crashes |
| `errors.log` | the app's log (appended across runs) |
| `cache/` | `curl-trace.log`, `tls-probe.log` |
| `cacert_core.pem`, `cacert.pem` | CA stores the app writes at startup: the small core store every connection loads, and the full bundle used only on fallback |
| `netstate.txt` | learned good IP per host and which hosts need the full CA store (see `docs/NETWORK-RESILIENCE.md`) |
| `usbhostfs.log` | `usbhostfs_pc` output |

`dist/` is git-ignored and never wiped by the script, so earlier logs survive.

## How it differs from the EBOOT

- **Data directory.** `src/paths.c` uses the folder `argv[0]` was launched from for data: next to the PRX
  on the PC under PSPLink, next to `EBOOT.PBP` on the Memory Stick. `make` and `make PSPLINK=1` share object files
  and only differ in the final link (`nhpsp.elf`/`EBOOT.PBP` vs `nhpsp-psplink.elf`/`.prx`).
- **Launch with the full `host0:/...` path** (the script does). A relative `ldstart nhpsp.prx` may not
  put `hostN:` in `argv[0]`, and the app would then fall back to the current directory instead of the PC.
- **Memory.** PSPLink and its modules take some user RAM, so heap numbers in the reader's diagnostics
  panel can differ slightly from a normal launch. Keep that in mind when chasing allocation failures.

## Crash addresses

PSPLink prints the fault address and module offset in the `pspsh` console. Resolve it with the staged ELF:

```sh
psp-addr2line -f -e dist/psplink/nhpsp.elf 0x<offset>
```
