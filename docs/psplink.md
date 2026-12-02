# Running NHPSP with PSPLink

`bash build.sh psplink` builds the app as an unencrypted PRX and stages it; `bash tools/psplink/run.sh` serves `NH_PSP_PSPLINK_YYYYMMDD/` to the PSP as `host0:/`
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
bash tools/psplink/run.sh                # build, launch, follow errors.log
bash tools/psplink/run.sh --build-only   # build and stage only
PSPLINK_PORT=10000 JOBS=2 USBHOSTFS_SUDO=0 bash tools/psplink/run.sh
```

Keep the terminal open (it is serving `host0:`). Press HOME on the PSP, then Ctrl-C. A live shell:
`pspsh -p 10000`.

## Where things go

`NH_PSP_PSPLINK_YYYYMMDD/` is `host0:/`:

| File | What |
| --- | --- |
| `nhpsp.prx`, `nhpsp.elf` | build output; the ELF is for symbolizing crashes |
| `errors.log` | the app's log (appended across runs) |
| `cache/` | `curl-trace.log`, `tls-probe.log` |
| `cacert_core.pem`, `cacert.pem` | CA stores the app writes at startup: the small core store every connection loads, and the full bundle used only on fallback |
| `netstate.txt` | learned good IP per host and which hosts need the full CA store (see `docs/CHANGELOG.md`) |
| `usbhostfs.log` | `usbhostfs_pc` output |

`NH_PSP_PSPLINK_*/` is git-ignored and never wiped by the script, so earlier logs survive.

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
psp-addr2line -f -e NH_PSP_PSPLINK_YYYYMMDD/nhpsp.elf 0x<offset>
```
