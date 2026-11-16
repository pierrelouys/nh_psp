#!/usr/bin/env bash
# Build NHPSP as an unencrypted PRX and run it through PSPLink: usbhostfs_pc
# serves dist/psplink as host0:/ and pspsh issues `ldstart host0:/nhpsp.prx`.
# The app writes cacert.pem, errors.log and cache/ next to the PRX (src/paths.c).
#
#   tools/psplink/run.sh               build, stage, launch, follow errors.log
#   tools/psplink/run.sh --build-only  build and stage only
#   PSPLINK_PORT=10000  JOBS=N  USBHOSTFS_SUDO=auto|0|1  (environment overrides; JOBS defaults to nproc)
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd -- "$SCRIPT_DIR/../.." && pwd)"
APP="nhpsp"
MODE="${1:---push}"
PORT="${PSPLINK_PORT:-10000}"
HOST_DIR="$ROOT/dist/psplink"
APP_LOG="$HOST_DIR/errors.log"

say() { printf '\033[1;34m[psplink]\033[0m %s\n' "$*"; }
die() { printf '\033[1;31m[error]\033[0m %s\n' "$*" >&2; exit 1; }
warn() { printf '\033[1;33m[warn]\033[0m %s\n' "$*" >&2; }

# On WSL2, attach the PSP from Windows through usbipd-win before starting
# usbhostfs_pc (uses attach-psp-wsl.ps1 and a single UAC prompt).
# shellcheck source=tools/psplink/wsl-usb.sh
source "$SCRIPT_DIR/wsl-usb.sh"

case "$MODE" in
  --push|--build-only) ;;
  *) die "Usage: $0 [--push|--build-only]" ;;
esac

# Resolve PSPDEV without requiring the user to export it.
if [[ -z "${PSPDEV:-}" ]]; then
  for candidate in "${HOME:-}/pspdev" "/home/${USER:-}/pspdev" "/usr/local/pspdev" "/opt/pspdev"; do
    if [[ -n "$candidate" && -x "$candidate/bin/psp-gcc" ]]; then
      PSPDEV="$candidate"
      break
    fi
  done
fi
if [[ -z "${PSPDEV:-}" ]]; then
  PSP_TOOL="$(command -v psp-gcc || command -v psp-config || true)"
  if [[ -n "$PSP_TOOL" ]]; then
    PSPDEV="$(cd -- "$(dirname -- "$PSP_TOOL")/.." && pwd)"
  fi
fi
if [[ -n "${PSPDEV:-}" && -d "$PSPDEV" ]]; then
  PSPDEV="$(cd -- "$PSPDEV" && pwd)"
  export PSPDEV
  export PATH="$PSPDEV/bin:$PATH"
else
  die "Could not find PSPDEV. Looked for \$HOME/pspdev, /home/\$USER/pspdev, /usr/local/pspdev and /opt/pspdev. Set PSPDEV explicitly if it is installed elsewhere."
fi

for tool in make psp-gcc psp-config psp-prxgen psp-fixup-imports; do
  command -v "$tool" >/dev/null 2>&1 || die "$tool not found. Check PSPDEV=$PSPDEV and PATH."
done
# tiny_webp.h is fetched by the Makefile the first time it is needed.
if [[ ! -s "$ROOT/third_party/tiny_webp.h" ]]; then
  command -v curl >/dev/null 2>&1 || die "third_party/tiny_webp.h is missing and curl is not installed to fetch it."
fi
say "Building $APP as a PSPLink PRX"
make -C "$ROOT" PSPLINK=1 -j"${JOBS:-$(nproc)}"

BUILT_PRX="$ROOT/$APP-psplink.prx"
BUILT_ELF="$ROOT/$APP-psplink.elf"
[[ -s "$BUILT_PRX" ]] || die "$BUILT_PRX was not produced. Inspect the make output above."

# Replace only the build artifacts; logs, cache/ and cacert.pem from earlier
# runs stay in place.
mkdir -p "$HOST_DIR"
cp "$BUILT_PRX" "$HOST_DIR/$APP.prx"
# Unstripped ELF next to the PRX for symbolizing crash addresses.
if [[ -s "$BUILT_ELF" ]]; then cp "$BUILT_ELF" "$HOST_DIR/$APP.elf"; fi

say "Staged $HOST_DIR:"
ls -lh "$HOST_DIR"
if [[ "$MODE" == "--build-only" ]]; then
  say "Build-only requested; output is $HOST_DIR"
  exit 0
fi

USBHOSTFS="$(command -v usbhostfs_pc || true)"
PSPSH="$(command -v pspsh || true)"
[[ -n "$USBHOSTFS" ]] || die "usbhostfs_pc not found in PSPDEV/bin."
[[ -n "$PSPSH" ]] || die "pspsh not found in PSPDEV/bin."
command -v timeout >/dev/null 2>&1 || die "timeout command not found."

# On WSL2 this runs Windows PowerShell/usbipd-win, requests elevation when
# bind/attach is needed, and waits until the PSP USB device is visible.
if is_wsl; then ensure_wsl_psp_attached; fi

HOSTFS_LOG="$HOST_DIR/usbhostfs.log"
# host0:/ maps directly to HOST_DIR. Pre-create the log so tail can follow it
# immediately; the app appends to it, so follow only what this launch adds.
touch "$APP_LOG"
LOG_START_LINE=$(( $(wc -l < "$APP_LOG") + 1 ))
# usbhostfs_pc has to open the PSP's USB node read/write. sudo is asked for only when that is not already
# possible: the node is user-accessible (udev rule from install-udev-rule.sh), or such a rule is installed.
# USBHOSTFS_SUDO=1 forces sudo, USBHOSTFS_SUDO=0 never uses it.
psp_usb_node() {
  local d
  for d in "${SYSFS_USB:-/sys/bus/usb/devices}"/*; do
    [[ -r "$d/idVendor" && -r "$d/idProduct" ]] || continue
    [[ "$(<"$d/idVendor")" == 054c && "$(<"$d/idProduct")" == 01c9 ]] || continue
    printf '/dev/bus/usb/%03d/%03d\n' "$((10#$(<"$d/busnum")))" "$((10#$(<"$d/devnum")))"
    return 0
  done
  return 1
}
usb_access_without_sudo() {
  local node
  if node="$(psp_usb_node)"; then [[ -r "$node" && -w "$node" ]]; return; fi
  # PSP not enumerated yet (PSPLink starts later): rely on an installed udev rule for it.
  grep -qsiE '054c.*01c9|01c9.*054c' /etc/udev/rules.d/*.rules /usr/lib/udev/rules.d/*.rules /lib/udev/rules.d/*.rules
}
SUDO=()
if [[ "$(uname -s)" == Linux && "${EUID:-$(id -u)}" -ne 0 && "${USBHOSTFS_SUDO:-auto}" != 0 ]]; then
  if [[ "${USBHOSTFS_SUDO:-auto}" == 1 ]] || ! usb_access_without_sudo; then
    command -v sudo >/dev/null 2>&1 || die "sudo is needed to access the PSP's USB device (or run tools/psplink/install-udev-rule.sh once, or set USBHOSTFS_SUDO=0)."
    say "USB access needs elevation; asking for sudo (tools/psplink/install-udev-rule.sh avoids this)."
    sudo -v
    SUDO=(sudo)
  else
    say "USB access to the PSP is already permitted; not using sudo."
  fi
fi

say "Starting usbhostfs_pc on port $PORT (host0:/ = $HOST_DIR)"
( cd "$HOST_DIR" && exec "${SUDO[@]}" "$USBHOSTFS" -v -b "$PORT" ) >"$HOSTFS_LOG" 2>&1 &
HOSTFS_PID=$!
LOG_TAIL_PID=""
cleanup() {
  if [[ -n "$LOG_TAIL_PID" ]]; then
    kill "$LOG_TAIL_PID" 2>/dev/null || true
    wait "$LOG_TAIL_PID" 2>/dev/null || true
  fi
  kill "$HOSTFS_PID" 2>/dev/null || true
  wait "$HOSTFS_PID" 2>/dev/null || true
}
trap cleanup EXIT INT TERM

say "Waiting for PSPLink on port $PORT; start PSPLink on the PSP and connect USB."
CONNECTED=0
for _ in $(seq 1 60); do
  if ! kill -0 "$HOSTFS_PID" 2>/dev/null; then
    cat "$HOSTFS_LOG" >&2 || true
    die "usbhostfs_pc exited before PSPLink connected."
  fi
  if timeout 3 "$PSPSH" -p "$PORT" -e "modlist" >/dev/null 2>&1; then
    CONNECTED=1
    break
  fi
  sleep 1
done
[[ "$CONNECTED" == 1 ]] || { cat "$HOSTFS_LOG" >&2 || true; die "PSPLink did not answer on port $PORT. Check USB passthrough and the PSPLink app."; }

say "Loading user PRX: host0:/$APP.prx"
LOAD_OUTPUT="$("$PSPSH" -p "$PORT" -e "ldstart host0:/$APP.prx" 2>&1 || true)"
printf '%s\n' "$LOAD_OUTPUT"
if grep -qiE '(^|[^a-z])(error|fail(ed)?)([^a-z]|$)' <<<"$LOAD_OUTPUT"; then
  "$PSPSH" -p "$PORT" -e "modlist" 2>&1 || true
  die "PSPLink reported a load failure. See the output above."
fi

say "App launched. It needs the PSP's Wi-Fi profile 1, as when run from the Memory Stick."
say "Logs on the PC: $APP_LOG and $HOST_DIR/cache/ (PSP paths: host0:/errors.log, host0:/cache/)"
say "Following errors.log below."
tail -n "+$LOG_START_LINE" -F "$APP_LOG" &
LOG_TAIL_PID=$!
say "Leave this terminal open to keep hostfs available. Press HOME on the PSP, then Ctrl-C here."
say "For a live PSPLink prompt in another terminal: pspsh -p $PORT"
while kill -0 "$HOSTFS_PID" 2>/dev/null; do sleep 1; done
